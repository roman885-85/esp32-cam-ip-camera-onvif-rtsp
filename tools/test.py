#!/usr/bin/env python3
"""Усі перевірки без плати: імітатор камери, міст і «GitHub» — на цьому комп'ютері.   python3 tools/test.py [тека для даних]
Потрібні: cc, make, ffmpeg з libx264, curl, Pillow; cJSON — з PlatformIO (перша збірка прошивки) або CJSON=тека у змінній середовища."""
import http.client, json, os, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
D = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else tempfile.mkdtemp(prefix='ipcam-test-')
PW = 'simtest-pw1'  # лише для імітатора
run = []


def bg(name, args, **env):
    os.makedirs(D, exist_ok=True)
    p = subprocess.Popen(args, env=dict(os.environ, **env), cwd=D, stdout=open(os.path.join(D, name + '.log'), 'w'), stderr=subprocess.STDOUT)
    run.append(p)
    return p


def sim(name, http, rtsp, cfg=None):
    """Імітатор із чистими налаштуваннями: перше налаштування — пароль; cfg — додаткові поля"""
    bg(name, [os.path.join(ROOT, 'host/build/ipcam-sim'), '-p', str(http), '-r', str(rtsp), '-d', os.path.join(D, name), '-m', os.path.join(ROOT, 'host/media')])
    for _ in range(50):
        try:
            c = http_call(http, 'GET', '/api/status')
            break
        except OSError:
            time.sleep(0.2)
    if c[1]['setup']:
        ck = http_call(http, 'POST', '/api/setup', {'admin_pass': PW})[2]
        time.sleep(1)
        if cfg:
            assert http_call(http, 'POST', '/api/config', cfg, ck)[0] == 200
            assert http_call(http, 'POST', '/api/save', {}, ck)[0] == 200


def http_call(port, method, path, body=None, ck=''):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=20)
    c.request(method, path, None if body is None else json.dumps(body), {'X-Requested-With': 'ipcam', 'Content-Type': 'application/json', 'Cookie': ck})
    r = c.getresponse()
    d = r.read()
    return r.status, json.loads(d or b'{}'), (r.getheader('Set-Cookie') or '').split(';')[0]


def check(title, *args):
    print('\n=== ' + title, flush=True)
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', args[0])] + [str(a) for a in args[1:]], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    bad = [s for s in r.stdout.splitlines() if 'ПОМИЛКА' in s or s.lstrip().startswith(('✘', '✗', 'Traceback'))]
    print('\n'.join(bad + r.stdout.splitlines()[-1:]) if not r.returncode else r.stdout, flush=True)
    return r.returncode


try:
    if not os.path.isdir(os.path.join(ROOT, 'host/media')):
        subprocess.run(['sh', 'gen_media.sh'], cwd=os.path.join(ROOT, 'host'), check=True)
    mk = ['make', '-s', '-j4'] + (['CJSON=' + os.path.abspath(os.environ['CJSON'])] if os.environ.get('CJSON') else [])
    subprocess.run(mk, cwd=os.path.join(ROOT, 'host'), check=True)
    rc = 0
    sim('onvif', 18090, 18590, {'onvif_set': True, 'onvif_h264': True})
    rc |= check('Камера: RTSP, ONVIF, HTTP', 'onvif_check.py', 'http://127.0.0.1:18090', 'admin', PW, 18590)
    for i in (1, 2, 3):
        sim('cam%d' % i, 18070 + i, 18460 + i)
    bg('bridge', [sys.executable, '-u', os.path.join(ROOT, 'bridge/bridge.py')], BRIDGE_DATA=os.path.join(D, 'bridge-data'),
       BRIDGE_HTTP_PORT='19090', BRIDGE_RTSP_PORT='19554', BRIDGE_ONVIF_PORT='19101')
    time.sleep(3)
    rc |= check('Міст: три камери', 'bridge_check.py', 'http://127.0.0.1:19090', 19554, '18461,18462,18463', 18071)
    for p in run:
        p.kill()
    sim('upd', 18190, 18690)  # лише щоб задати пароль; далі цю теку бере update_check.py
    run[-1].kill()
    time.sleep(0.5)
    rc |= check('Оновлення з GitHub', 'update_check.py', os.path.join(D, 'upd-work'), os.path.join(D, 'upd'), PW)
finally:
    for p in run:
        p.kill()
print('\nУсе гаразд' if not rc else '\nЄ помилки; журнали — у %s' % D)
sys.exit(bool(rc))
