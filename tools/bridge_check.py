#!/usr/bin/env python3
"""Перевірка моста (bridge/bridge.py) на імітаторах камер:  bridge_check.py http://127.0.0.1:19090 19554 18554,18555,18556 18080
Міст має бути щойно запущений із порожньою папкою даних; паролі — лише тестові."""
import http.client, json, re, socket, subprocess, sys, time
from urllib.parse import quote, urlsplit
base, rtsp, ports, http0 = sys.argv[1], int(sys.argv[2]), [int(x) for x in sys.argv[3].split(',')], int(sys.argv[4])
CAMH = sys.argv[5] if len(sys.argv) > 5 else '127.0.0.1'  # адреса камер, як її бачить міст (міст у віртуальній машині — інша)
u = urlsplit(base)
cookie = ''
ok = bad = 0


def t(name, cond, extra=''):
    global ok, bad
    ok, bad = ok + bool(cond), bad + (not cond)
    print('%s %s%s' % ('+' if cond else '- ПОМИЛКА', name, '' if cond and not extra else '  ' + str(extra)))


def call(p, d=None, xrw='ipcam-bridge', ck=None):
    global cookie
    c = http.client.HTTPConnection(u.hostname, u.port, timeout=40)
    h = {'Cookie': cookie if ck is None else ck}
    if d is not None:
        h.update({'Content-Type': 'application/json'}, **({'X-Requested-With': xrw} if xrw else {}))
    c.request('GET' if d is None else 'POST', p, None if d is None else json.dumps(d), h)
    r = c.getresponse()
    b = r.read()
    sc = r.getheader('Set-Cookie')
    if sc and ck is None:
        cookie = sc.split(';')[0]
    return r.status, json.loads(b) if 'json' in (r.getheader('Content-Type') or '') else b


def rtsp1(method, path, host='127.0.0.1', extra='', via='127.0.0.1'):
    s = socket.create_connection((via, rtsp), 5)
    s.sendall(('%s rtsp://%s:%d%s RTSP/1.0\r\nCSeq: 1\r\n%s\r\n' % (method, host, rtsp, path, extra)).encode())
    s.settimeout(10)
    d = s.recv(4096).decode()
    s.close()
    return int(d.split()[1])


def probe(path, pw, tr='tcp'):
    r = subprocess.run(['ffprobe', '-v', 'error', '-rtsp_transport', tr, '-show_entries', 'stream=codec_name,width,height', '-of', 'json',
                        'rtsp://admin:%s@127.0.0.1:%d/%s' % (quote(pw, safe=''), rtsp, path)], capture_output=True, timeout=40)
    try:
        return json.loads(r.stdout or '{}').get('streams', []), r.stderr.decode()[-200:]
    except ValueError:
        return [], r.stderr.decode()[-200:]


PW, CPW = 'bridge-test-1', 'simtest-pw1'
t('перший запуск: потрібен пароль', call('/api/info')[1]['setup'])
t('без входу стан закритий', call('/api/state')[0] == 401)
t('короткий пароль не береться', call('/api/setup', {'user': 'admin', 'pass': 'abc'})[0] == 400)
t('запит без заголовка відхилено', call('/api/setup', {'user': 'admin', 'pass': PW}, xrw='')[0] == 403)
t('пароль задано', call('/api/setup', {'user': 'admin', 'pass': PW})[0] == 200)
t('повторно задати не можна', call('/api/setup', {'user': 'x', 'pass': 'інший-пароль'})[0] == 400)
t('стан відкрито після входу', call('/api/state')[0] == 200)
t('підроблена кука не діє', call('/api/state', ck='bridge=99999999999.' + '0' * 64)[0] == 401)
t('невірний вхід відхилено', call('/api/login', {'user': 'admin', 'pass': 'не той'}, ck='')[0] == 403)
t('вхід', call('/api/login', {'user': 'admin', 'pass': PW})[0] == 200)
t('порожній пароль камери не береться', call('/api/cam', {'host': CAMH})[0] == 400)
t('небезпечна адреса не береться', call('/api/cam', {'host': '-i /etc/passwd', 'pass': 'x'})[0] == 400)
r = call('/api/probe', {'host': CAMH, 'rtsp_port': ports[0], 'pass': CPW})[1]
t('перевірка зв’язку бачить відео і звук', r.get('ok') and r['audio'], r)
r = call('/api/probe', {'host': CAMH, 'rtsp_port': ports[0], 'pass': 'не той'})[1]
t('перевірка зв’язку бачить невірний пароль', not r['ok'] and 'пароль' in r['err'], r)
r = call('/api/probe', {'host': CAMH, 'rtsp_port': 1, 'pass': CPW})[1]
t('перевірка зв’язку бачить відмову', not r['ok'], r)
for i, p in enumerate(ports):
    r = call('/api/cam', {'host': CAMH, 'rtsp_port': p, 'http_port': http0 + i, 'pass': CPW, 'name': 'Камера %d' % (i + 1)})
    t('додано камеру %d' % (i + 1), r[0] == 200 and r[1]['id'] == 'cam%d' % (i + 1), r)
t('ту саму вдруге не додати', call('/api/cam', {'host': CAMH, 'rtsp_port': ports[0], 'pass': CPW})[0] == 400)
time.sleep(14)
st = call('/api/state')[1]
t('усі камери працюють', all(c['state'] == 'ok' and c['fps'] > 1 for c in st['cams']), [(c['id'], c['state'], c['fps'], c['kbps'], c['err']) for c in st['cams']])
t('пароль камер назовні не віддається', CPW not in json.dumps(st) and CPW not in json.dumps(call('/api/log')[1]))
for c in st['cams']:
    s, e = probe(c['id'], CPW)
    t('%s: H.264 + звук (TCP)' % c['id'], [x['codec_name'] for x in s] == ['h264', 'pcm_mulaw'], [x.get('width') for x in s] or e)
if len(sys.argv) <= 5:  # UDP крізь переадресацію портів віртуальної машини не проходить
    s, e = probe('cam1', CPW, 'udp')
    t('cam1: H.264 + звук (UDP)', [x['codec_name'] for x in s] == ['h264', 'pcm_mulaw'], e)
t('cam1 з чужим паролем — відмова', not probe('cam1', 'не той')[0])
t('OPTIONS: камера є — 200', rtsp1('OPTIONS', '/cam2') == 200)
t('OPTIONS: за адресою камери — 200', rtsp1('OPTIONS', '/cam-' + CAMH) == 200)
t('OPTIONS: чужа адреса — 404', rtsp1('OPTIONS', '/cam-10.9.8.7') == 404)
t('DESCRIBE без пароля — 401', rtsp1('DESCRIBE', '/cam1') == 401)
# відповідь на виклик камери (чужий nonce) Synology шле після кожного перенаправлення — це не помилка пароля, лякати нею не треба
def bad_lines():
    return sum('невірне ім' in x for x in call('/api/log')[1]['log'])
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as us:  # запити зі 127.0.0.1 міст у журнал не пише — йдемо через адресу мережі
    us.connect(('192.0.2.1', 9))
    LAN = us.getsockname()[0]
n0 = bad_lines()
c1 = rtsp1('DESCRIBE', '/cam1', extra='Authorization: Digest username="admin", realm="x", nonce="camera", uri="/", response="0"\r\n', via=LAN)
n1 = bad_lines()
c2 = rtsp1('DESCRIBE', '/cam1', extra='Authorization: Basic YWRtaW46eHh4\r\n', via=LAN)
t('журнал: чужий nonce — просто 401, невірний пароль — із записом', (c1, c2, n1 - n0, bad_lines() - n1) == (401, 401, 0, 1), (c1, c2, n0, n1))
t('DESCRIBE неіснуючої — 404', rtsp1('DESCRIBE', '/cam9') == 404)
j = call('/api/snap?id=cam2')
t('кадр для сторінки — JPEG', j[0] == 200 and j[1][:2] == b'\xff\xd8', len(j[1]))
call('/api/cam', {'id': 'cam2', 'on': False})
t('вимкнена камера: OPTIONS 404', rtsp1('OPTIONS', '/cam2') == 404)
call('/api/cam', {'id': 'cam2', 'on': True, 'audio': False, 'height': 720, 'crf': 28})
call('/api/cam', {'id': 'cam3', 'pass': 'не той'})
time.sleep(9)
st = {c['id']: c for c in call('/api/state')[1]['cams']}
s, e = probe('cam2', CPW)
t('cam2: 720 рядків, без звуку', [(x['codec_name'], x['height']) for x in s] == [('h264', 720)], s or e)
t('cam3: невірний пароль видно', st['cam3']['state'] == 'auth', st['cam3']['state'])
t('cam3: OPTIONS 503 — камера піде напряму', rtsp1('OPTIONS', '/cam3') == 503)
t('cam1 працює без перерви', st['cam1']['state'] == 'ok' and st['cam1']['restarts'] == 0, st['cam1']['restarts'])
call('/api/cam', {'id': 'cam3', 'pass': CPW})
time.sleep(6)
t('cam3: пароль виправлено — працює', call('/api/state')[1]['cams'][2]['state'] == 'ok')

# --- порт камери на мосту: ONVIF для регістраторів і веб-меню самої камери
import base64 as b64, hashlib as hl, http.client as hcl, os as _os
OP = [c for c in call('/api/state')[1]['cams'] if c['id'] == 'cam1'][0]['onvif_port']
def soap(act, host='127.0.0.1', pw=CPW):
    n, ts = _os.urandom(16), time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    dg = b64.b64encode(hl.sha1(n + ts.encode() + pw.encode()).digest()).decode()
    ns = 'http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-'
    x = ('<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" xmlns:trt="http://www.onvif.org/ver10/media/wsdl" xmlns:tt="http://www.onvif.org/ver10/schema">'
         '<s:Header><Security xmlns="%ssecext-1.0.xsd"><UsernameToken><Username>admin</Username><Password Type="http://docs.oasis-open.org/wss/2004/01/'
         'oasis-200401-wss-username-token-profile-1.0#PasswordDigest">%s</Password><Nonce>%s</Nonce><Created xmlns="%sutility-1.0.xsd">%s</Created>'
         '</UsernameToken></Security></s:Header><s:Body>%s</s:Body></s:Envelope>') % (ns, dg, b64.b64encode(n).decode(), ns, ts, act)
    c = hcl.HTTPConnection('127.0.0.1', OP, timeout=10)
    c.request('POST', '/onvif/media_service', x, {'Content-Type': 'application/soap+xml', 'Host': '%s:%d' % (host, OP)})
    r = c.getresponse()
    return r.status, r.read().decode()
c_, x = soap('<trt:GetVideoEncoderConfigurations/>')
t('ONVIF через міст: H264, а не JPEG', c_ == 200 and '>H264<' in x and '>JPEG<' not in x, c_)
tok = re.search(r'Profiles[^>]*token="([^"]+)"', soap('<trt:GetProfiles/>')[1]).group(1)
GSU = '<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup><trt:ProfileToken>%s</trt:ProfileToken></trt:GetStreamUri>' % tok
c_, x = soap(GSU, 'nas.example')
t('ONVIF через міст: адреса потоку — моста, як його назвав регістратор', re.search(r'rtsp://nas\.example:\d+/cam1<', x) is not None, re.findall(r'rtsp://[^<]*', x))
t('ONVIF через міст: чужий пароль — відмова', soap('<trt:GetProfiles/>', pw='не той')[0] != 200)
def cam(m, p, body=None, h={}):
    c = hcl.HTTPConnection('127.0.0.1', OP, timeout=20)
    c.request(m, p, body, dict({'X-Requested-With': 'ipcam'}, **h))
    return c.getresponse()
r = cam('GET', '/', h={'Accept-Encoding': 'gzip'}); d = r.read()
t('меню камери через міст: сторінка', r.status == 200 and r.getheader('Content-Encoding') == 'gzip' and len(d) > 3000, '%s, %d байт' % (r.status, len(d)))
t('меню камери: без входу налаштувань не видно', cam('GET', '/api/config').status == 401)
r = cam('POST', '/api/login', json.dumps({'user': 'admin', 'pass': CPW}), {'Content-Type': 'application/json'}); r.read()
ck = (r.getheader('Set-Cookie') or '').split(';')[0]
t('меню камери: своя кука для кожної камери', ck.startswith('sid_cam1='))
ck = 'bridge=%s; id=%s; sid=%s; %s' % ('a' * 64, 'b' * 900, 'c' * 32, ck)  # куки інших служб того самого сервера
t('меню камери: вхід і налаштування', r.status == 200 and 'fps' in json.loads(cam('GET', '/api/config', h={'Cookie': ck}).read()))
r = cam('GET', '/mjpeg', h={'Cookie': ck}); t0 = time.time(); n = 0
while time.time() - t0 < 2:
    n += r.read1(65536).count(b'--ipcamframe')
t('меню камери: живий перегляд іде потоком', n > 10, '%d кадрів за 2 с' % n)
r.close()
r = cam('POST', '/api/ota', b'\x00' * 1400000, {'Cookie': ck, 'Content-Type': 'application/octet-stream'}); d = r.read()
t('меню камери: великий файл доходить до камери цілим (не прошивка — відмова камери)', 400 <= r.status < 600 and r.status not in (413, 502), '%s %s' % (r.status, d[:120].decode('utf-8', 'replace')))
t('видалення', call('/api/cam/delete', {'id': 'cam3'})[0] == 200 and len(call('/api/state')[1]['cams']) == 2)
t('вихід', call('/api/logout', {})[0] == 200 and call('/api/state')[0] == 401)
print('Разом: %d добре, %d помилок' % (ok, bad))
sys.exit(bad > 0)
