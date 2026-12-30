#!/usr/bin/env python3
"""Проверка сервера на поддельном портале: настоящие адреса и ключи здесь не нужны.

  ./build.py --asan && python3 tests/test_server.py [dist/ilook-asan]
"""
import http.server
import json
import re
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXE = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else ROOT / 'dist/ilook-asan'
KEY = 'FAKE-key-0123456789'
SEGMENT = {i: bytes((i * 7 + j) % 251 for j in range(200_000 + i)) for i in range(12)}


class Portal(http.server.BaseHTTPRequestHandler):
    """The portal and the video server in one."""
    protocol_version = 'HTTP/1.1'
    asked = []          # requests as they came
    fetched = []        # (path, Range)
    down = False
    cut = {}            # path -> how many times to break off in the middle
    slow = {}           # path -> seconds before the answer
    no_range = False
    lock = threading.Lock()

    def log_message(self, *a):
        pass

    @property
    def base(self):
        return f'http://127.0.0.1:{self.server.server_port}'

    def film(self, fid, **more):
        return {'type': 'stream', 'title': f'Фильм «{fid}» & "Ко"', 'fid': str(fid), 'img': f'{self.base}/img/{fid}.jpg',
                'request': {'cmd': 'flick', 'fid': fid}, 'url': f'{self.base}/{KEY}/{fid}/master.m3u8',
                'year': '2024', 'duration': 100, 'rating_kp': '7.45', 'fhd': 1, 'description': 'Кинопоиск: 7.4\nО чём <фильм>',
                **more}

    def answer(self, q):
        if q.get('key') != KEY:
            return {'type': 'error', 'description': 'subscription required'}
        cmd, fid = q.get('cmd'), q.get('fid')
        at, limit = q.get('offset', 0), q.get('limit') or 20
        if q == {'key': KEY}:
            names = ['фильмы', 'сериалы', 'пусто'] + [f'раздел номер {i}' for i in range(8)]
            return {'type': 'videoportal', 'items': [
                {'type': 'category', 'title': n, 'request': {'cmd': 'flicks', 'fid': i + 1, 'offset': 0, 'limit': 0}}
                for i, n in enumerate(names)], 'controls': {'filters': [
                    {'title': 'Год', 'items': [{'title': '2024', 'request': {'filter': 'on', 'years': '2024'}}]},
                    {'title': 'Жанр', 'items': [{'title': 'Драма', 'request': {'filter': 'on', 'genre': 4}}]}]}}
        if cmd == 'flicks' and fid == 3:
            return {'type': 'category', 'count': 0, 'items': []}
        if cmd == 'flicks' and fid == 2:
            return {'items': [{'type': 'multistream', 'title': 'Сериал. Сезон 1.', 'fid': 700, 'img': f'{self.base}/img/700.jpg',
                               'request': {'cmd': 'flick', 'fid': 700}, 'description': 'Про сериал', 'year': 2020}]}
        if cmd == 'flicks' or q.get('filter'):
            items = [self.film(1000 + i) for i in range(at, min(150, at + limit))]
            return {'count': 150, 'items': items + ([{'type': 'next', 'title': '>>'}] if at + limit < 150 else [])}
        if cmd == 'search':
            return {'items': [self.film(1001, title=q['query'])] if q['query'] != 'нет' else []}
        if cmd == 'flick' and fid == 700:
            return {'type': 'multistream', 'items': [
                {'type': 'stream', 'title': f'Серия {i}', 'fid': 700 + i, 'request': {'cmd': 'flick', 'fid': 700 + i},
                 'url': f'{self.base}/{KEY}/{700 + i}/master.m3u8'} for i in (1, 2, 3)]}
        if cmd == 'flick':
            voices = [{'index': i, 'name': n, 'default': i == 1, 'url': f'{self.base}/{KEY}/{fid}/voice{i}.m3u8'}
                      for i, n in ((0, 'und'), (1, 'русский'), (2, 'Оригинал'))]
            return {**self.film(fid), 'audio': voices if fid != 1002 else None}
        return {}

    def reply(self, body, ctype='application/json', status=200, extra=()):
        self.send_response(status)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        q = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        with self.lock:
            self.asked.append(q)
        if Portal.down:
            self.close_connection = True
            return
        self.reply(json.dumps(self.answer(q), ensure_ascii=bool(len(self.asked) % 2)).encode())

    def do_GET(self):
        with self.lock:
            self.fetched.append((self.path, self.headers.get('Range')))
        if self.path.startswith('/img/'):
            return self.reply(b'\xff\xd8JPEG' + self.headers.get('Accept', '').encode(), 'image/jpeg')
        m = re.fullmatch(rf'/{KEY}/(\d+)/(master|voice\d|v\d+|seg(\d+))\.(m3u8|ts)', self.path)
        if not m:
            return self.reply(b'', status=404)
        fid, name = int(m[1]), m[2]
        if name.startswith(('master', 'voice')):
            v = name if name != 'master' else 'v'
            tag = '#EXT-X-STREAM-INF:BANDWIDTH=1,RESOLUTION={},CODECS="{},mp4a.40.2"\n{}\n'
            uhd = tag.format('3840x2160', 'hev1.2.4.L150', 'v2160.m3u8')
            rest = tag.format('1280x536', 'avc1.64001f', 'v720.m3u8') + tag.format('1920x804', 'avc1.640028', 'v1080.m3u8') + \
                tag.format('1920x1080', 'avc1.6e0028', 'v9999.m3u8')
            return self.reply(('#EXTM3U\n' + uhd + (rest if fid != 1003 else '')).encode())
        if name.startswith('v'):
            return self.reply(('#EXTM3U\n#EXT-X-TARGETDURATION:10\n#EXT-X-PLAYLIST-TYPE:VOD\n' + ''.join(
                f'#EXTINF:10.0,\nseg{i}.ts\n' for i in range(12)) + '#EXT-X-ENDLIST\n').encode())
        time.sleep(Portal.slow.get(self.path, 0))
        body, status, extra = SEGMENT[int(m[3])], 200, []
        r = re.fullmatch(r'bytes=(\d+)-', self.headers.get('Range') or '')
        if r and not Portal.no_range:
            extra = [('Content-Range', f'bytes {r[1]}-{len(body) - 1}/{len(body)}')]
            body, status = body[int(r[1]):], 206
        with self.lock:
            breaks = Portal.cut.get(self.path, 0)
            if breaks:
                Portal.cut[self.path] = breaks - 1
        if not breaks:
            return self.reply(body, 'video/mp2t', status, extra)
        self.send_response(status)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body[:len(body) // 3])
        self.close_connection = True


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], ConnectionError):      # the server under test hangs up when a film changes
            super().handle_error(request, client_address)


class Case(unittest.TestCase):
    log = True

    def setUp(self):
        Portal.asked, Portal.fetched, Portal.down, Portal.cut, Portal.slow, Portal.no_range = [], [], False, {}, {}, False
        self.portal = Server(('127.0.0.1', 0), Portal)
        threading.Thread(target=self.portal.serve_forever, daemon=True).start()
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.config = self.dir / 'ilook.txt'
        self.link = f'portal::[key:{KEY}]http://127.0.0.1:{self.portal.server_port}/api/v1/'
        self.config.write_text(f'PORTAL={self.link}\n')
        self.start()

    def start(self):
        with socketserver.TCPServer(('127.0.0.1', 0), None) as s:
            self.port = s.server_address[1]
        self.run_ = subprocess.Popen([EXE, '--config', self.config, '--dir', self.dir / 'state', '--port', str(self.port),
                                      *(('--log', self.dir / 'ilook.log') if self.log else ())],
                                     stderr=subprocess.PIPE)
        for _ in range(100):
            try:
                self.raw('/none')
            except urllib.error.HTTPError:
                return
            except OSError:
                time.sleep(0.05)
        self.fail('the server did not start')

    def stop(self):
        self.run_.terminate()
        err = self.run_.communicate(timeout=10)[1].decode()
        self.assertNotIn('ERROR', err, err)
        self.assertNotIn('runtime error', err, err)

    def tearDown(self):
        self.stop()
        # the key stays in the link file, whatever happened
        for f in [*(self.dir / 'state').iterdir(), *self.dir.glob('ilook.log')]:
            self.assertNotIn(KEY, f.read_text(), f.name)
        self.portal.shutdown()
        self.portal.server_close()
        self.tmp.cleanup()

    def raw(self, path, method='GET', **headers):
        r = urllib.request.Request(f'http://127.0.0.1:{self.port}{path}', method=method, headers=headers)
        with urllib.request.urlopen(r, timeout=30) as a:
            return a.status, a.read()

    def get(self, path, method='GET'):
        body = self.raw(path, method)[1].decode()
        self.assertNotIn(KEY, body)
        return ET.fromstring(body)

    def titles(self, path):
        return [x.get('title') for x in self.get(path)]

    def play(self, key):
        part = self.get(f'/library/metadata/{key}?play=1').find('.//Part')
        self.assertIsNotNone(part)
        return urllib.parse.urlparse(part.get('key')).path

    def tab(self, title):
        return next(x.get('key') for x in self.get('/library/sections') if x.get('title') == title)


class Link(Case):
    def test_forms(self):
        for body in (self.link, f'PORTAL = "{self.link}"\r\nQUALITY=720\r\n', f'\ufeff# note\r\nportal={self.link}  \r\n',
                     self.link.replace('portal::', ''), self.link.replace('key:', ' KEY : ').replace(']', ' ] ')):
            with self.subTest(body.replace(KEY, '…')):
                self.config.write_bytes(body.encode())
                self.assertIsNone(self.get('/status').get('error'))
        self.config.write_bytes(f'PORTAL={self.link}\r\n'.encode('utf-16'))
        self.assertIsNone(self.get('/status').get('error'))

    def test_problems(self):
        self.config.write_text('PORTAL=http://example.com/\n')
        self.assertIn('не распознана', self.get('/status').get('title'))
        self.config.write_text('# nothing\nPORTAL=\n')
        self.assertIn('Нужна ссылка', self.get('/status').get('title'))
        self.config.unlink()
        self.assertIn('Нужна ссылка', self.get('/status').get('title'))
        self.config.write_bytes((ROOT / 'device/ilook.txt').read_bytes())
        self.assertIn('Нужна ссылка', self.get('/status').get('title'))
        self.config.write_text(self.link.replace(KEY, 'other'))
        s = self.get('/status')
        self.assertIn('не принял ключ', s.get('title'))
        self.assertIn('subscription required', s.get('error'))
        self.config.write_text(self.link)                           # picked up without a restart
        self.assertIsNone(self.get('/status').get('error'))

    def test_offline(self):
        Portal.down = True
        self.assertIn('не отвечает', self.get('/status').get('title'))
        Portal.down = False
        self.assertIsNone(self.get('/status').get('error'))


class Catalog(Case):
    def setUp(self):
        super().setUp()
        self.get('/status')

    def test_tabs(self):
        t = self.titles('/library/sections')
        self.assertEqual(t[:3], ['Продолжить', 'Фильмы', 'Сериалы'])
        self.assertEqual(t[-3:], ['Жанры', 'Годы', 'Ещё'])
        self.assertLessEqual(160 + 60 + sum(len(x) * 16 + 52 for x in t + ['Поиск']), 1920)
        self.assertLessEqual(len(t) + 1, 12)
        more = self.titles('/library/more')
        self.assertNotIn('Пусто', t + more)
        self.assertEqual(len(t) - 4 + len(more), 10)

    def test_pages(self):
        tab, seen = self.tab('Фильмы'), []
        for start in range(0, 150, 60):
            page = self.get(f'{tab}?X-Plex-Container-Start={start}&X-Plex-Container-Size=60')
            self.assertEqual(page.get('totalSize'), '150')
            seen += [x.get('ratingKey') for x in page]
        self.assertEqual(seen, [f'f{1000 + i}' for i in range(150)])
        self.assertEqual(len(self.get(f'{tab}?X-Plex-Container-Start=150')), 0)
        self.assertTrue(all(q['key'] == KEY for q in Portal.asked))
        self.assertEqual(self.get(tab)[0].get('sub'), '2024 · 1 ч 40 мин · КП 7.5')
        genre = self.get('/library/genres')[0]
        self.assertEqual(len(self.get(genre.get('key'))), 60)
        self.assertEqual(Portal.asked[-1].get('genre') or Portal.asked[-2].get('genre'), 4)

    def test_search(self):
        found = self.titles('/search?query=' + urllib.parse.quote('Ёж "в\\тумане" & Ко'))
        self.assertEqual(found, ['Ёж "в\\тумане" & Ко'])
        self.assertEqual(self.titles('/search?query=' + urllib.parse.quote('нет')), [])

    def test_offline_page(self):
        tab = self.tab('Фильмы')
        Portal.down = True
        self.assertIn('не отвечает', self.get(tab).get('title'))
        Portal.down = False
        self.assertEqual(len(self.get(tab)), 60)

    def test_poster_never_webp(self):
        self.get(self.tab('Фильмы'))
        self.assertIn(b'image/jpeg', self.raw('/img/f1000?w=240&h=360')[1])


class Watching(Case):
    def setUp(self):
        super().setUp()
        self.get('/status')
        self.get(self.tab('Фильмы'))
        self.get(self.tab('Сериалы'))
        self.get('/library/metadata/s700/children')

    def at(self, key, minutes, length=100, state='playing'):
        self.get(f'/:/timeline?ratingKey={key}&state={state}&time={minutes * 60000}&duration={length * 60000}')

    def again(self):
        self.stop()
        self.start()
        self.get('/status')

    def test_film(self):
        self.at('f1000', 0)
        self.assertEqual(len(self.get('/library/recent')), 0)       # only a glance
        self.at('f1000', 30)
        self.at('f1001', 10)
        self.again()
        recent = self.get('/library/recent')
        self.assertEqual([x.get('ratingKey') for x in recent], ['f1001', 'f1000'])
        self.assertEqual(recent[1].get('viewOffset'), str(30 * 60000))
        self.play('f1000')                                          # still opens after a restart
        self.at('f1000', 98)
        self.assertEqual([x.get('ratingKey') for x in self.get('/library/recent')], ['f1001'])
        self.assertEqual(self.get('/library/metadata/f1000')[0].get('viewCount'), '1')

    def test_storage_is_spared(self):
        places = self.dir / 'state' / 'places.tsv'
        self.at('f1000', 30)
        first = places.stat()
        for minute in range(31, 41):                                # a running film: not at every report
            self.at('f1000', minute)
        self.assertEqual(places.stat().st_ino, first.st_ino)
        self.assertEqual(self.get('/library/metadata/f1000')[0].get('viewOffset'), str(40 * 60000))
        self.at('f1000', 41, state='paused')
        self.assertIn('f1000\t%d\t' % (41 * 60000), places.read_text())
        self.at('f1000', 42)
        self.at('f1000', 43, state='stopped')
        self.again()
        self.assertEqual(self.get('/library/recent')[0].get('viewOffset'), str(43 * 60000))

    def test_no_log_unless_asked(self):
        self.stop()
        self.log = False
        (self.dir / 'ilook.log').unlink()
        self.start()
        self.get('/status')
        self.get(self.tab('Фильмы'))
        self.play('f1000')
        self.at('f1000', 30)
        self.assertEqual([str(f) for f in self.dir.rglob('*.log')], [])
        self.assertFalse(Path('/tmp/ilook.log').exists())

    def test_series(self):
        self.at('e701', 20, 45)
        self.again()
        r = self.get('/library/recent')[0]
        self.assertEqual((r.get('title'), r.get('sub'), r.get('parentRatingKey')), ('Сериал. Сезон 1.', 'Серия 1', 's700'))
        self.get('/:/scrobble?key=e701')
        self.assertEqual(self.get('/library/recent')[0].get('sub'), 'Серия 2')
        self.at('e702', 44, 45)
        self.assertEqual(self.get('/library/recent')[0].get('sub'), 'Серия 3')
        self.get('/:/scrobble?key=e703')
        self.assertEqual(len(self.get('/library/recent')), 0)
        self.assertEqual([x.get('viewCount') for x in self.get('/library/metadata/s700/children')], ['1'] * 3)

    def test_voice(self):
        def voices(key):
            return {x.get('title'): x.get('selected') for x in self.get(f'/library/metadata/{key}').iter('Stream')}
        self.assertEqual(voices('e701'), {'Дорожка 1': None, 'Русский': '1', 'Оригинал': None})
        self.get('/library/parts/e701?audioStreamID=2', 'PUT')
        self.again()
        self.get(self.tab('Сериалы'))
        self.get('/library/metadata/s700/children')
        self.assertEqual(voices('e702')['Оригинал'], '1')           # the whole season
        self.get(self.tab('Фильмы'))
        self.play('e702')
        self.assertIn(f'/{KEY}/702/voice2.m3u8', [p for p, _ in Portal.fetched])
        self.assertEqual(voices('f1002'), {})


class Playing(Case):
    def setUp(self):
        super().setUp()
        self.get('/status')
        self.get(self.tab('Фильмы'))

    def fetched(self, name):
        return [r for p, r in Portal.fetched if p.endswith('/' + name)]

    def test_plays(self):
        index = self.play('f1000')
        self.assertTrue(self.fetched('v1080.m3u8'))
        names = [x for x in self.raw(index)[1].decode().split('\n') if x and x[0] != '#']
        self.assertEqual(names, [f'{i}.ts' for i in range(12)])
        base = index.rsplit('/', 1)[0]
        for i in range(12):
            self.assertEqual(self.raw(f'{base}/{i}.ts')[1], SEGMENT[i])
        self.assertEqual(len([p for p, _ in Portal.fetched if 'seg' in p]), 12)      # each once
        status, body = self.raw(f'{base}/11.ts', Range='bytes=1000-1999')
        self.assertEqual((status, body), (206, SEGMENT[11][1000:2000]))
        with self.assertRaises(urllib.error.HTTPError):
            self.raw(f'{base}/12.ts')

    def test_quality(self):
        self.config.write_text(f'PORTAL={self.link}\nQUALITY=720\n')
        self.get('/status')
        self.play('f1000')
        self.assertTrue(self.fetched('v720.m3u8'))
        self.assertFalse(self.fetched('v1080.m3u8'))

    def test_only_hdr(self):
        a = self.get('/library/metadata/f1003?play=1')
        self.assertIn('4K', a.get('error'))

    def test_broken_connection(self):
        for no_range in (False, True):
            with self.subTest(no_range=no_range):
                Portal.no_range = no_range
                Portal.cut = {f'/{KEY}/1000/seg{i}.ts': 2 for i in (0, 1, 5)}
                base = self.play('f1000').rsplit('/', 1)[0]
                for i in (0, 1, 5):
                    self.assertEqual(self.raw(f'{base}/{i}.ts')[1], SEGMENT[i])
                self.assertEqual(set(Portal.cut.values()), {0})

    def test_log_tells_who_was_late(self):
        Portal.slow = {f'/{KEY}/1000/seg3.ts': 1.0}
        base = self.play('f1000').rsplit('/', 1)[0]
        for i in range(5):
            self.assertEqual(self.raw(f'{base}/{i}.ts')[1], SEGMENT[i])
        log = (self.dir / 'ilook.log').read_text()
        self.assertRegex(log, r'segment 3: 195 KB in 1\d\d\d ms, answer after 1\d\d\d ms, tries 1, player at 3, 0 ready ahead')
        self.assertRegex(log, r'segment 3: the player waited \d+ ms for data')
        self.assertNotRegex(log, r'segment [0124]: the player waited')

    def test_seek_and_next_film(self):
        base = self.play('f1000').rsplit('/', 1)[0]
        for i in (0, 9, 3, 11):
            self.assertEqual(self.raw(f'{base}/{i}.ts')[1], SEGMENT[i])
        other = self.play('f1001').rsplit('/', 1)[0]
        self.assertNotEqual(base, other)
        with self.assertRaises(urllib.error.HTTPError):
            self.raw(f'{base}/0.ts')
        self.assertEqual(self.raw(f'{other}/2.ts')[1], SEGMENT[2])


def main():
    if len(sys.argv) > 1:
        unittest.main()
    # every test has a portal and a server of its own, so they all run side by side
    names = [t.id().split('.', 1)[1] for c in Case.__subclasses__() for t in unittest.defaultTestLoader.loadTestsFromTestCase(c)]
    runs = [(n, subprocess.Popen([sys.executable, __file__, str(EXE), n], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)) for n in names]
    bad = 0
    for name, run in runs:
        out = run.communicate(timeout=120)[0].decode()
        print('ok  ' if run.returncode == 0 else 'FAIL', name)
        if run.returncode:
            bad += 1
            print(out)
    print(f'{len(runs) - bad} of {len(runs)} passed')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main()
