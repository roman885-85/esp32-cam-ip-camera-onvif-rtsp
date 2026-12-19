#!/usr/bin/env python3
"""Перевірка оновлень «з GitHub» без GitHub: свій сервер із вдалими й зіпсованими випусками, імітатор камери і міст.
Запуск: python3 tools/update_check.py тека_для_даних [тека_даних_імітатора пароль]   (потрібні host/build/ipcam-sim, curl, ffmpeg)"""
import hashlib, http.client, http.server, io, json, os, re, signal, subprocess, sys, threading, time, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import bridge_zip
D = os.path.abspath(sys.argv[1])
os.makedirs(D, exist_ok=True)
REPO = re.search(r"^REPO = '([^']+)'", open(os.path.join(ROOT, 'bridge/bridge.py'), encoding='utf-8').read(), re.M).group(1)
assert REPO == re.search(r'UPDATE_REPO "([^"]+)"', open(os.path.join(ROOT, 'src/update.h'), encoding='utf-8').read()).group(1), 'камера і міст дивляться на різні проєкти'
good = bad = 0


def t(name, ok, info=''):
    global good, bad
    good, bad = good + bool(ok), bad + (not ok)
    print('%s %s %s' % ('+' if ok else '- ПОМИЛКА', name, '' if ok else info), flush=True)


FILES = {}  # шлях після /REPO/releases/ → bytes


class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def do_GET(self):
        p = self.path
        if p.startswith('/cdn/'):  # GitHub віддає файли через перенаправлення
            b = FILES.get(p[5:])
            self.send_response(200)
            self.send_header('Content-Length', str(len(b)))
            self.end_headers()
            self.wfile.write(b)
        elif p.startswith('/%s/releases/' % REPO) and p.split('/releases/', 1)[1] in FILES:
            self.send_response(302)
            self.send_header('Location', '/cdn/' + p.split('/releases/', 1)[1])
            self.send_header('Content-Length', '0')
            self.end_headers()
        else:
            self.send_error(404)


srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
threading.Thread(target=srv.serve_forever, daemon=True).start()
GH = 'http://127.0.0.1:%d' % srv.server_port


def release(ver, fw, bver='2.0', bz=b'', **over):
    FILES.clear()
    f = {'file': 'fw-%s.bin' % ver, 'size': len(fw), 'sha256': hashlib.sha256(fw).hexdigest()}
    f.update(over)
    FILES['latest/download/latest.json'] = json.dumps({'version': ver, 'date': '2026-12-19', 'notes': 'Що нового:\n— «перевірка»', 'firmware': f,
        'bridge': {'version': bver, 'file': 'b.zip', 'size': len(bz), 'sha256': hashlib.sha256(bz).hexdigest()}}).encode()
    FILES['download/v%s/fw-%s.bin' % (ver, ver)] = fw
    FILES['download/v%s/b.zip' % ver] = bz


def call(port, method, path, body=None, hdr=None):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=60)
    h = dict(hdr or {})
    if body is not None:
        body = json.dumps(body)
        h['Content-Type'] = 'application/json'
    c.request(method, path, body, h)
    r = c.getresponse()
    d = r.read()
    try:
        j = json.loads(d or b'{}')
    except ValueError:
        j = d
    return r.status, j, r.getheader('Set-Cookie') or ''


# ---------------------------------------------------------------- камера
CP, SIMD, PW = 18191, os.path.join(D, 'cam'), 'simtest-pw1'
if len(sys.argv) > 3:
    SIMD, PW = sys.argv[2], sys.argv[3]
sim = subprocess.Popen([os.path.join(ROOT, 'host/build/ipcam-sim'), '-p', str(CP), '-r', '18691', '-d', SIMD, '-m', os.path.join(ROOT, 'host/media')],
                       env=dict(os.environ, IPCAM_UPD_BASE=GH), stdout=open(os.path.join(D, 'sim.log'), 'w'), stderr=subprocess.STDOUT)
try:
    time.sleep(2)
    X = {'X-Requested-With': 'ipcam'}
    ck = call(CP, 'POST', '/api/login', {'user': 'admin', 'pass': PW}, X)[2].split(';')[0]
    X['Cookie'] = ck
    cam = lambda m, p, b=None: call(CP, m, p, b, X)

    def wait(st='idle', sec=25):
        for _ in range(sec * 5):
            j = cam('GET', '/api/update')[1]
            if j['state'] == st:
                break
            time.sleep(0.2)
        return j

    def check():
        cam('POST', '/api/update/check', {})
        return wait()

    t('камера: без входу стан оновлень закритий', call(CP, 'GET', '/api/update')[0] == 401)
    cur = cam('GET', '/api/update')[1]['cur']
    t('камера: встановлювати нічого — відмова', cam('POST', '/api/update/install', {})[0] == 409)
    j = check()
    t('камера: випусків немає — зрозуміла причина', 'немає випусків' in j['err'], j)
    FW = b'\xe9' + os.urandom(1 << 20)
    release(cur, FW)
    j = check()
    t('камера: та сама версія — не нова', j['latest'] == cur and not j['newer'] and not j['err'], j)
    release('1.0.99', FW)
    t('камера: старіша версія — не нова', not check()['newer'])
    release('99.0.1', FW)
    j = check()
    t('камера: нова версія, дата, опис', j['newer'] and j['latest'] == '99.0.1' and j['date'] == '2026-12-19' and '«перевірка»' in j['notes'], j)
    t('камера: номер нової версії у /api/status', cam('GET', '/api/status')[1]['upd'] == '99.0.1')
    for name, kw, want in (('чужа контрольна сума', {'sha256': '0' * 64}, 'контрольна сума'), ('інший розмір', {'size': len(FW) + 5}, 'розмір')):
        release('99.0.1', FW, **kw)
        check()
        cam('POST', '/api/update/install', {})
        j = wait()
        t('камера: %s — відмова, камера працює далі' % name, want in j['err'] and j['newer'], j)
    release('99.0.1', b'PK' + FW)
    check()
    cam('POST', '/api/update/install', {})
    t('камера: файл не прошивка — відмова', 'не прошивка' in wait()['err'])
    time.sleep(3)
    t('камера: після невдалих спроб відео йде', cam('GET', '/api/status')[1]['video']['fps'] > 1)
    for name, raw in (('сміття замість опису', b'<html>'), ('підступне ім\'я файла', json.dumps({'version': '99.1', 'firmware': {'file': '../x.bin', 'size': 1 << 20, 'sha256': '0' * 64}}).encode())):
        FILES['latest/download/latest.json'] = raw
        t('камера: %s — відмова' % name, 'некоректний' in check()['err'])
    release('99.0.2', FW)
    check()
    cam('POST', '/api/update/install', {})
    j = wait('reboot')
    t('камера: встановлення — записано саме цей файл', j['state'] == 'reboot' and open(os.path.join(SIMD, 'ota.bin'), 'rb').read() == FW, j)
finally:
    sim.kill()

# ---------------------------------------------------------------- міст
BP, BD = 19190, os.path.join(D, 'bridge-%d' % os.getpid())


def bzip(ver, patch=None):
    """Архів моста з іншим номером версії (і, за бажанням, зіпсований)"""
    src = zipfile.ZipFile(io.BytesIO(bridge_zip.build()))
    out = io.BytesIO()
    with zipfile.ZipFile(out, 'w') as z:
        for i in src.infolist():
            d = src.read(i)
            if i.filename.endswith('/bridge.py'):
                d = re.sub(rb"(?m)^VERSION = '[^']+'", b"VERSION = '%s'" % ver.encode(), d)
                if patch:
                    assert patch[0] in d
                    d = d.replace(patch[0], patch[1], 1)
            z.writestr(i.filename, d)
    return out.getvalue()


env = dict(os.environ, BRIDGE_DATA=BD, BRIDGE_HTTP_PORT=str(BP), BRIDGE_RTSP_PORT='19654', BRIDGE_ONVIF_PORT='19301', BRIDGE_UPD_BASE=GH)
blog, stop, proc = open(os.path.join(D, 'bridge.log'), 'w'), False, [None]


def supervisor():  # як Docker чи systemd: впав — запускаємо знову
    while not stop:
        proc[0] = subprocess.Popen([sys.executable, '-u', os.path.join(ROOT, 'bridge/bridge.py')], env=env, stdout=blog, stderr=subprocess.STDOUT)
        proc[0].wait()
        time.sleep(0.2)


def info(want=None, sec=25):
    for _ in range(sec * 4):
        try:
            v = call(BP, 'GET', '/api/info')[1]['ver']
            if want is None or v == want:
                return v
        except OSError:
            v = None
        time.sleep(0.25)
    return v


try:
    threading.Thread(target=supervisor, daemon=True).start()
    v0 = info()
    Y = {'X-Requested-With': 'ipcam-bridge'}
    Y['Cookie'] = call(BP, 'POST', '/api/setup', {'user': 'admin', 'pass': 'bridge-test-1'}, Y)[2].split(';')[0]
    br = lambda p, b=None: call(BP, 'GET' if b is None else 'POST', p, b, Y)
    t('міст: без входу оновити не можна', call(BP, 'POST', '/api/update/install', {}, {'X-Requested-With': 'ipcam-bridge'})[0] == 401)
    release('99.0.2', FW, v0, bzip(v0))
    j = br('/api/update/check', {})[1]
    t('міст: та сама версія — не нова', not j['newer'] and j['latest'] == v0 and not j['err'], j)
    release('99.0.2', FW, '90.1', bzip('90.1'))
    FILES['download/v99.0.2/b.zip'] += b'x'
    br('/api/update/check', {})
    r = br('/api/update/install', {})
    t('міст: зіпсований архів — відмова', r[0] == 400 and 'сума' in r[1]['err'], r)
    release('99.0.2', FW, '90.1', bzip('90.1', (b'\nMAX_CAMS', b'\n!!!\nMAX_CAMS')))
    br('/api/update/check', {})
    r = br('/api/update/install', {})
    t('міст: версія з помилкою не запускається — відмова', r[0] == 400 and info() == v0, r)
    release('99.0.2', FW, '90.1', bzip('90.1'))
    br('/api/update/check', {})
    r = br('/api/update/install', {})
    t('міст: оновлено й перезапущено, вхід зберігся', r[0] == 200 and info('90.1') == '90.1' and br('/api/state')[0] == 200, r)
    proc[0].send_signal(signal.SIGTERM)
    time.sleep(1.5)
    t('міст: після перезапуску служби — оновлена версія', info() == '90.1')
    release('99.0.2', FW, '90.2', bzip('90.2', (b"    Camera.vsync = ffmpeg_vsync_args()\n", b"    os._exit(3)\n")))
    br('/api/update/check', {})
    br('/api/update/install', {})
    time.sleep(1.5)
    t('міст: версія, що падає на старті, за п\'ять спроб поступається встановленій', info(v0, 40) == v0)
finally:
    stop = True
    if proc[0]:
        proc[0].kill()
print('Разом: %d добре, %d помилок' % (good, bad))
sys.exit(bool(bad))
