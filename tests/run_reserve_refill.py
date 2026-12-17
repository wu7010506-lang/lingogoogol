#!/usr/bin/env python3
"""Check real reserve workers against delayed/retried local batch responses."""
from collections import Counter
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import threading
from urllib.parse import urlsplit, parse_qs

source = Path(__file__).resolve().parents[1]
fixture_path = source/'tests/run_spaces.py'
fixture = {'__file__': str(fixture_path)}
exec(compile(fixture_path.read_text().split("with tempfile.TemporaryDirectory(prefix='storage-spaces-')")[0],
             str(fixture_path), 'exec'), fixture)


class Server(ThreadingHTTPServer):
    request_queue_size = 128
    daemon_threads = True


class Handler(fixture['Handler']):
    def do_GET(self):
        if self.path.startswith('/fixture/release'):
            count = int(parse_qs(urlsplit(self.path).query)['count'][0])
            self.server.release.release(count)
            return self.reply(200, {})
        if self.path == '/fixture/status':
            with self.server.lock:
                value = {'active': self.server.active, 'maximum': self.server.maximum,
                         'attempts': self.server.attempts}
            return self.reply(200, value)
        if self.path.startswith('/drive/v3/files/generateIds'):
            try:
                assert self.headers.get('X-Fixture-Account') == 'user1@storage-ai-project1.iam.gserviceaccount.com'
                query = parse_qs(urlsplit(self.path).query)
                count = int(query['count'][0])
                space = query['space'][0]
                assert space == 'drive'
                with self.server.lock:
                    self.server.attempts += 1
                    self.server.active += 1
                    self.server.maximum = max(self.server.maximum, self.server.active)
                    attempt = self.server.attempts
                    self.server.requested_counts.append(count)
                if self.server.mode == 'near-empty-balance':
                    assert self.server.release.acquire(timeout=20), 'Fixture response was never released'
                with self.server.lock:
                    self.server.active -= 1
                if self.server.mode == 'empty-retry' and attempt == 1:
                    return self.reply(503, {'error': {'errors': [{'reason': 'backendError'}]}})
                ids = [f'gen-{attempt}-{i}' for i in range(count)]
                return self.reply(200, {'kind': 'drive#generatedIds', 'space': space, 'ids': ids})
            except Exception as error:
                self.server.errors.append(str(error))
                return self.reply(400, {})
        self.server.errors.append('Unexpected request: '+self.path)
        self.reply(400, {})

    def do_POST(self):
        self.server.errors.append('Unexpected POST placeholder create in generateIds mode: ' + self.path)
        self.reply(400, {})


with tempfile.TemporaryDirectory(prefix='storage-reserve-refill-') as directory:
    test = Path(directory)
    fixture['compile_source']('storage/google/easy/.cpp', source/'tests/mock_google_easy.cpp', test/'easy.obj')
    fixture['compile_source']('storage/storage.cpp', source/'tests/reserve_refill.cpp', test/'test.obj')
    fixture['link'](test/'test.exe', test/'test.obj', test/'easy.obj')
    for dll in (fixture['runtime']/'bin').glob('*.dll'):
        shutil.copy2(dll, test/dll.name)
    for mode, initial, attempts in [('full', 2000, 0), ('high-watermark-edge', 1999, 0),
                                    ('partial-fill', 450, 2), ('near-empty-balance', 0, 2),
                                    ('empty-retry', 0, 3)]:
        server = Server(('127.0.0.1', 0), Handler)
        server.lock = threading.Lock()
        server.release = threading.Semaphore(0)
        server.errors = []
        server.mode = mode
        server.attempts = server.active = server.maximum = 0
        server.requested_counts = []
        # Each scenario replaces the complete queue, including its tail edit.
        (test/'test-queue.tail').unlink(missing_ok=True)
        (test/'test-queue').write_text(json.dumps([f'reserved-{i}' for i in range(initial)]))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            run = subprocess.run(['wine64', str(test/'test.exe'), mode], cwd=test,
                env={**os.environ, 'WINEDEBUG': '-all', 'STORAGE_GPU_TEST_PORT': str(server.server_port)},
                capture_output=True, text=True, timeout=30)
            assert run.returncode == 0, (run.stdout, run.stderr, server.errors)
            assert not server.errors, server.errors
            assert server.maximum <= 2, (mode, server.maximum)
            assert server.attempts == attempts, (mode, server.attempts)
            if mode == 'partial-fill': assert server.requested_counts == [1000, 550], server.requested_counts
            print(run.stdout, end='', flush=True)
        finally:
            server.release.release(4)
            server.shutdown(); server.server_close()
    print('PASS: <=2 per-SA / <=4 per-project generateIds refills, 1000/2000 watermarks, zero placeholder POSTs.')
