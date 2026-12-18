"""Run with Python 3 and the path to the Release DLNA self-test executable."""

import concurrent.futures
import http.server
import math
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import xml.etree.ElementTree as ET


def exercise(shape, rate, bits, delay, tracks=1, buffer_ms=1000, watcher=False):
    # Each invocation gets a private ini, log directory and executable. Do not
    # let a running Apple Music session supply a duration to the test.
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        exe = shutil.copy2(sys.argv[1], root)
        config = root / 'AMExclusive'
        config.mkdir()
        seconds = 11 if watcher else 6
        if watcher:
            shutil.copy2(exe, root / 'am_exclusive_media_control.exe')
        (config / 'am-exclusive.ini').write_text(
            f'[dlna]\nbind_interface=127.0.0.1\nwav_id3_metadata=0\nfollow_track_duration={int(watcher)}\n', encoding='utf-8')
        service = 'urn:av-openhome-org:service:Playlist:1'
        transport = 'urn:av-openhome-org:service:Transport:1'
        actions = []
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        pulls = []

        def pull(url):
            # A short probe and a later playback GET read overlapping bytes.
            with opener.open(url, timeout=5) as response:
                probe = response.read(65536)
            time.sleep(delay)
            request = urllib.request.Request(url, headers={'Range': 'bytes=44-'}) if tracks > 1 else url
            with opener.open(request, timeout=10) as response:
                data = response.read()
                assert len(data) == int(response.headers['Content-Length'])
                if tracks > 1:
                    assert response.status == 206 and data.startswith(probe[44:])
                    return data
                assert data.startswith(probe)
                if shape == 'wav':
                    assert len(data) == 44 + 6 * rate * 2 * (bits // 8)
                else:
                    assert data.startswith(b'fLaC')

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def reply(self, xml):
                data = xml.encode()
                self.send_response(200)
                self.send_header('Content-Type', 'text/xml')
                self.send_header('Content-Length', str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_GET(self):
                self.reply(f'<root><device><friendlyName>Loopback</friendlyName>'
                           f'<UDN>uuid:test</UDN><serviceList><service><serviceType>{service}</serviceType>'
                           '<controlURL>/playlist</controlURL></service>'
                           f'<service><serviceType>{transport}</serviceType>'
                           '<controlURL>/transport</controlURL></service></serviceList></device></root>')

            def do_POST(self):
                body = ET.fromstring(self.rfile.read(int(self.headers['Content-Length'])))
                action = self.headers['SOAPAction'].strip('"').split('#')[1]
                actions.append(action)
                namespace = transport if self.path == '/transport' else service
                value = ''
                if action == 'Insert':
                    self.server.url = body.findtext('.//Uri')
                    after = int(body.findtext('.//AfterId'))
                    value = f'<NewId>{after + 1}</NewId>'
                    if after:
                        pulls.append(pool.submit(pull, self.server.url))
                elif action == 'Play':
                    pulls.append(pool.submit(pull, self.server.url))
                self.reply('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                           f'<u:{action}Response xmlns:u="{namespace}">{value}</u:{action}Response>'
                           '</s:Body></s:Envelope>')

        with concurrent.futures.ThreadPoolExecutor() as pool, \
                http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                result = subprocess.run([exe, f'http://127.0.0.1:{server.server_port}/desc.xml',
                                         str(seconds * tracks), shape, str(rate), str(bits), str(seconds), str(buffer_ms),
                                         'watcher' if watcher else 'fixed'],
                                        env=dict(os.environ, PUBLIC=directory), capture_output=True,
                                        text=True, timeout=45)
            finally:
                server.shutdown()
            assert result.returncode == 0 and len(pulls) == tracks, result.stdout
            # One initial reset. A natural end must survive Stop, Close and destruction.
            assert actions.count('Stop') == 1, actions
            audio = [job.result() for job in pulls]
            if tracks > 1:
                frames = b''.join(audio)
                assert len(frames) == tracks * seconds * rate * 4
                for i, (left, right) in enumerate(struct.iter_unpack('<hh', frames)):
                    expected = int(12000 * math.sin(2 * math.pi * 440 * i / rate))
                    assert left == right and abs(left - expected) <= 1, (i, left, right, expected)
                print('Verified', len(frames) // 4, 'consecutive stereo frames across', tracks, 'tracks')
        samples = [int(x) / rate for x in re.findall(r'pumpFrames=(\d+)', result.stdout)]
        start_ms = int(re.search(r'startMs=(\d+)', result.stdout)[1])
        print(shape, rate, bits, 'start ms', start_ms, 'reader delay', delay,
              'unsent seconds', samples, flush=True)
        if buffer_ms == 3000:
            assert 2900 <= start_ms <= 3800, result.stdout
            return
        assert start_ms < 700, result.stdout
        # The sender grants one second of burst credit. The probe must read
        # 64 KiB before it sleeps, even when prefill is shorter than that.
        probe_sec = max(start_ms / 1000, 65536 / (rate * 2 * (bits // 8)))
        expected = max(0, probe_sec + delay - 1)
        assert abs(samples[0] - expected) < .35, result.stdout
        assert samples[-1] == 0, result.stdout


if __name__ == '__main__':
    with concurrent.futures.ThreadPoolExecutor() as workers:
        jobs = [workers.submit(exercise, *case) for case in [
            ('flac-file', 44100, 16, 1.5), ('wav', 44100, 24, 0), ('wav', 192000, 24, 1.5),
            ('wav', 44100, 16, 0, 3), ('flac-file', 44100, 24, 0, 1, 3000),
            ('wav', 44100, 16, 0, 2, 1000, True)]]
        for job in jobs:
            job.result()
