"""Local OpenHome phone with a five-second playback threshold, no LAN access."""
import concurrent.futures
import http.client
import http.server
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import xml.etree.ElementTree as ET

import numpy as np
import soundfile as sf


def exercise(rate, bits, shape, tracks=1, probe_delay=0):
    seek = shape in ('seek', 'seek-fast')
    seconds = 11 if seek else 35 if shape == 'lead' else 12 if shape == 'recovery' else 7
    watcher = shape in ('delayed', 'recovery', 'seek', 'seek-fast')
    switching = shape in ('automatic', 'manual', 'shortfile')
    clock_requests = []
    service = 'urn:av-openhome-org:service:Playlist:1'
    clock_service = 'urn:av-openhome-org:service:Time:1'
    pulls, actions, starts, leads = [], [], [], []
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def pull(url, ready, index):
        hz, depth = (192000, 24) if switching and index else (rate, bits)
        if shape == 'recovery' and index == 1:
            threading.Timer(1.0, lambda: (Path(directory) / 'second').touch()).start()
        with opener.open(urllib.request.Request(url, headers={'User-Agent': 'BubbleUPnP UPnP/1.1'}),
                         timeout=10) as probe:
            prefix = probe.read(65536)
        time.sleep(probe_delay)
        request = urllib.request.Request(url, headers={'User-Agent': 'stagefright/1.2 (Linux;Android 17)'})
        with opener.open(request, timeout=12) as response:
            head = response.read(hz * 2 * (depth // 8) * (1 if shape == 'seek-fast' else 5))
            assert head.startswith(prefix)
            ready.set()
            if shape == 'lead':
                ready_at = time.monotonic()
                head += response.read(hz * 2 * (depth // 8) * 14)
                leads.append(19 - (time.monotonic() - ready_at))
                head += response.read(hz * 2 * (depth // 8) * 14)
                leads.append(33 - (time.monotonic() - ready_at))
            if shape == 'recovery' and index == 1:
                # The file length was frozen before the new duration arrived.
                # Read exactly the actual twelve seconds of verbatim FLAC.
                data = head + response.read(first_size[0] - len(head))
                (Path(directory) / 'third').touch()
                return data
            if shape == 'shortfile' and not index:
                data = head + response.read(rate * 2 * (bits // 8) * 2)
                assert len(data) == 7 * rate * 2 * (bits // 8)
                return data
            if shape == 'manual' and not index:
                try:
                    response.read()
                except (OSError, http.client.IncompleteRead):
                    pass
                return head
            data = head + response.read()
            assert len(data) == int(response.headers['Content-Length'])
            if watcher and not index:
                first_size.append(len(data))
                if seek:
                    (Path(directory) / 'second').touch()
                if shape == 'delayed':
                    threading.Timer(4.2, lambda: (Path(directory) / 'second').touch()).start()
            if watcher and index == 1:
                (Path(directory) / 'third').touch()
            return data

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def reply(self, body, status=200):
            data = body.encode()
            self.send_response(status)
            self.send_header('Content-Type', 'text/xml')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            self.reply(f'<root><device><friendlyName>BubbleUPnP (Loopback)</friendlyName>'
                       f'<UDN>uuid:test</UDN><serviceList><service><serviceType>{service}</serviceType>'
                       '<controlURL>/playlist</controlURL></service>'
                       f'<service><serviceType>{clock_service}</serviceType>'
                       '<controlURL>/time</controlURL></service></serviceList></device></root>')

        def do_POST(self):
            body = ET.fromstring(self.rfile.read(int(self.headers['Content-Length'])))
            action = self.headers['SOAPAction'].strip('"').split('#')[1]
            actions.append(action)
            if seek and action in ('DeleteAll', 'Insert', 'Play') and actions.count(action) == 1:
                self.reply('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                           '<s:Fault><detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0">'
                           '<errorCode>501</errorCode><errorDescription>Failed to acquire lock in milliseconds: 500.'
                           '</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>', 500)
                return
            value = ''
            namespace = clock_service if action == 'Time' else service
            if action == 'Time':
                clock_requests.append(time.monotonic())
                position = 4
                if shape == 'recovery':
                    position = 10 if len(clock_requests) == 1 else 12
                value = f'<TrackCount>0</TrackCount><Duration>600</Duration><Seconds>{position}</Seconds>'
            if action == 'Id':
                value = '<Value>2</Value>'
            if action == 'TransportState':
                value = '<Value>Playing</Value>'
            if action == 'SeekId':
                assert shape == 'recovery' and body.findtext('.//Value') == '3'
                assert len(clock_requests) >= 2 and time.monotonic() - clock_requests[0] >= 2
                pulls.append(pool.submit(pull, self.server.url, threading.Event(), len(pulls)))
            if action == 'DeleteAll' and clock_requests:
                clock_requests.append(time.monotonic())
            if action == 'Insert':
                self.server.url = body.findtext('.//Uri')
                after = int(body.findtext('.//AfterId'))
                value = f'<NewId>{after + 1}</NewId>'
                if after and not (shape == 'recovery' and after == 2):
                    pulls.append(pool.submit(pull, self.server.url, threading.Event(), len(pulls)))
            elif action == 'Play':
                ready = threading.Event()
                begin = time.monotonic()
                pulls.append(pool.submit(pull, self.server.url, ready, len(pulls)))
                ready.wait(7.5)
                starts.append(time.monotonic() - begin)
            self.reply('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                       f'<u:{action}Response xmlns:u="{namespace}">{value}</u:{action}Response>'
                       '</s:Body></s:Envelope>')

    with tempfile.TemporaryDirectory() as directory, concurrent.futures.ThreadPoolExecutor() as pool, \
            http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        exe = shutil.copy2(sys.argv[1], directory)
        first_size = []
        if watcher:
            shutil.copy2(exe, Path(directory) / 'am_exclusive_media_control.exe')
        config = Path(directory) / 'AMExclusive'
        config.mkdir()
        (config / 'am-exclusive.ini').write_text(
            f'[dlna]\nbind_interface=127.0.0.1\nfollow_track_duration={int(watcher)}\n', encoding='utf-8')
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            env = dict(os.environ, PUBLIC=directory)
            if seek:
                env['AME_TEST_SEEK'] = '1'
            elif watcher:
                env['AME_TEST_LATE'] = '1'
            if shape == 'recovery':
                env['AME_TEST_RECOVERY'] = '1'
            result = subprocess.run([exe, f'http://127.0.0.1:{server.server_port}/desc.xml',
                                     str(seconds * tracks), 'flac-file' if watcher or shape == 'lead' else shape,
                                     str(rate), str(bits), str(seconds), '1000',
                                     'watcher' if watcher else 'catchup' if shape == 'lead' else 'fixed'],
                                    env=env, capture_output=True,
                                    text=True, timeout=45)
        finally:
            server.shutdown()
        log = (config / 'am-exclusive-dlna.log').read_text(encoding='utf-8')
        assert result.returncode == 0 and len(pulls) == (2 if switching else tracks), (result.stdout[-300:], actions, log[-500:])
        if shape == 'lead':
            assert len(leads) == 2 and all(2.1 <= lead <= 3.1 for lead in leads), leads
        if shape == 'delayed':
            assert log.count('durationMs=7000') == 3, log
        if shape == 'recovery':
            assert 'SMTC late durationMs=12000' in log and actions.count('SeekId') == 1, log
        if seek:
            assert actions[:6] == ['DeleteAll'] * 2 + ['Insert'] * 2 + ['Play'] * 2, actions
            assert 'SeekSecondAbsolute' not in actions, actions  # would seek twice in a suffix file
            assert 'absolutePositionMs=4001' in log, log
        assert actions.count('Play') == actions.count('DeleteAll') == (2 if seek or shape in ('manual', 'shortfile') else 1), actions
        if tracks == 4:
            assert actions.count('DeleteId') == 1 and 'Delete' not in actions, actions
        if shape == 'shortfile':
            assert len(clock_requests) == 2 and 3 <= clock_requests[1] - clock_requests[0] < 5, clock_requests
        for index, job in enumerate(pulls):
            try:
                data = job.result()
            except Exception as exc:
                raise AssertionError((shape, index, actions, log[-1600:])) from exc
            if shape == 'manual' and not index:
                continue  # the user deliberately skipped the first track
            if shape == 'shortfile' and not index:
                continue  # deliberately incomplete entity tested above
            if switching and index:
                rate, bits = 192000, 24
            if shape == 'recovery' and index == 1:
                # STREAMINFO still declares the immutable placeholder length.
                data = pulls[0].result()[:42] + data[42:]
            # Stream straight through. sf.read() seeks to sample zero even on
            # a freshly opened file, which predates the first packet on seek.
            with sf.SoundFile(io.BytesIO(data)) as stream:
                audio, hz = stream.read(dtype='int32'), stream.samplerate
            offset = rate * 4001 // 1000 if seek and not index else 0
            assert hz == rate and audio.shape == (rate * seconds - offset, 2), (audio.shape, hz)
            frames = np.arange(offset, rate * seconds) + (0 if switching else index * rate * seconds)
            if seek:
                pts = subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'a',
                                               '-show_entries', 'packet=pts', '-of', 'csv=p=0', '-'], input=data)
                assert int(pts.splitlines()[0]) == offset, pts[:50]
            expected = (12000 * np.sin(2 * np.pi * 440 * frames / rate)).astype('int32')
            assert np.max(np.abs((audio >> (32 - bits)) - expected[:, None])) <= 1
            if shape == 'flac-file':
                # Last frame must end exactly at the last real sample, even
                # for players that ignore STREAMINFO's total sample count.
                assert (len(data) - 42) < rate * seconds * 2 * (bits // 8) + (rate * seconds // 4096 + 1) * 16
        print(shape, rate, bits, len(pulls), 'Play wait', starts, 'lead', leads, flush=True)
        assert max(starts) < 2.5 + probe_delay, starts


if __name__ == '__main__':
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as workers:
        jobs = [workers.submit(exercise, *case) for case in [
            (44100, 16, 'seek', 2), (192000, 24, 'seek-fast'),
            (44100, 16, 'flac-file', 4), (48000, 24, 'wav'),
            (96000, 24, 'flac-file', 1, .35), (192000, 24, 'flac-file'),
            (44100, 16, 'automatic'), (44100, 16, 'manual'), (44100, 16, 'shortfile'),
            (96000, 24, 'delayed', 3), (44100, 16, 'recovery', 3), (96000, 24, 'lead')]]
        for job in jobs:
            job.result()
