#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Міст IP-камер ESP32-CAM: багато камер «MJPEG + звук» → «H.264 + звук» для регістраторів (Synology, Hikvision та ін.).

Навіщо. Датчик камери віддає HD лише як MJPEG. Synology не вміє звук у MJPEG (так сказано в її довідці), Hikvision не показує
MJPEG в IP-каналах. Міст бере потік кожної камери, кодує відео в H.264 (ffmpeg, libx264), звук G.711 пропускає без змін і віддає
регістраторам по RTSP та ONVIF. Камери від моста не залежать: мосту немає — вони працюють напряму, як завжди.

Запуск:  python3 bridge.py     (Python 3.8+, ffmpeg з libx264; зовнішніх бібліотек не треба)
Усі налаштування — на веб-сторінці http://адреса-сервера:8090 (камери, паролі, якість). Змінні середовища (необов'язкові):
  BRIDGE_DATA       папка з налаштуваннями, типово ./data
  BRIDGE_HTTP_PORT  порт веб-сторінки, типово 8090
  BRIDGE_RTSP_PORT  порт потоків, типово 8554
  BRIDGE_ONVIF_PORT перший порт ONVIF для регістраторів (камера 1 — цей, камера 2 — наступний…), типово 8101
  BRIDGE_LOG        1 — вести журнал ще й у файлі data/bridge.log (до 2 МБ); у Docker і systemd не потрібно
  FFMPEG            шлях до ffmpeg
Те саме можна задати в рядку запуску: python3 bridge.py BRIDGE_HTTP_PORT=8091 FFMPEG=/шлях/ffmpeg
Паролі камер лежать лише у файлі data/config.json (доступ тільки власнику файлу), у журнал і на сторінку не потрапляють."""
import base64, collections, hashlib, hmac, http.client, io, json, os, re, secrets, select, shutil, signal, socket, socketserver, ssl, struct, subprocess, sys
import tempfile, threading, time, urllib.error, urllib.request, zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, quote, unquote, urlsplit

VERSION = '2.3'
REPO = 'roman885-85/esp32-cam-ip-camera-onvif-rtsp'  # звідси беруться нові версії моста й прошивки камер
REALM = 'ipcam-bridge'
for _a in sys.argv[1:]:
    if re.match(r'^(BRIDGE_[A-Z_]+|FFMPEG|FFPROBE)=', _a):
        os.environ[_a.split('=', 1)[0]] = _a.split('=', 1)[1]
HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.abspath(os.environ.get('BRIDGE_DATA') or os.path.join(HERE, 'data'))
APP = os.path.join(DATA, 'app')  # сюди лягають оновлення з GitHub: тека самої програми може бути закрита для служби
BASE = os.environ.get('BRIDGE_BASE') or os.path.join(HERE, 'bridge.py')  # встановлена програма (з неї починається кожен запуск)
HTTP_PORT = int(os.environ.get('BRIDGE_HTTP_PORT') or 8090)
RTSP_PORT = int(os.environ.get('BRIDGE_RTSP_PORT') or 8554)
ONVIF_PORT = int(os.environ.get('BRIDGE_ONVIF_PORT') or 8101)
FFMPEG = os.environ.get('FFMPEG') or 'ffmpeg'
FFPROBE = os.environ.get('FFPROBE') or (os.path.join(os.path.dirname(FFMPEG), 'ffprobe' + ('.exe' if os.name == 'nt' else ''))
                                        if os.path.dirname(FFMPEG) else 'ffprobe')
LOGFILE = os.path.join(DATA, 'bridge.log') if os.environ.get('BRIDGE_LOG') == '1' else ''
MAX_CAMS = 32
PRESETS = ('ultrafast', 'superfast', 'veryfast', 'faster', 'fast', 'medium')
NONCE = secrets.token_hex(8)
NOWIN = {'creationflags': 0x08000000} if os.name == 'nt' else {}  # Windows: без чорного вікна ffmpeg

LOG = collections.deque(maxlen=600)
_log_lock = threading.Lock()


def mask(s):
    """Прибрати пароль із рядка перед записом у журнал"""
    return re.sub(r'(://[^:/@\s]+):[^@\s]*@', r'\1:***@', s)


def log(msg):
    ln = time.strftime('%d.%m %H:%M:%S ') + msg
    with _log_lock:
        LOG.append(ln)
        try:
            sys.stdout.write(ln + '\n')
            sys.stdout.flush()
        except (OSError, ValueError, AttributeError):  # служба Windows: консолі немає
            pass
        if LOGFILE:
            try:
                if os.path.isfile(LOGFILE) and os.path.getsize(LOGFILE) > 1 << 20:
                    os.replace(LOGFILE, LOGFILE + '.1')
                with open(LOGFILE, 'a', encoding='utf-8') as h:
                    h.write(ln + '\n')
            except OSError:
                pass


def ffmpeg_rtsp_args(ms):
    """Вхід RTSP: лише TCP, межа мовчання й підпис моста для камери. До ffmpeg 5 (Ubuntu 22.04, Debian 11) межа звалась -stimeout,
    а -timeout означав «чекати вхідного з'єднання»; підпис у старих версіях — -user-agent"""
    if ffmpeg_rtsp_args.known is None:
        try:
            ffmpeg_rtsp_args.known = subprocess.run([FFMPEG, '-hide_banner', '-h', 'demuxer=rtsp'], stdout=subprocess.PIPE,
                                                    stderr=subprocess.STDOUT, timeout=10, **NOWIN).stdout.decode('utf-8', 'replace')
        except (OSError, subprocess.SubprocessError):
            return ['-rtsp_transport', 'tcp']
    k = ffmpeg_rtsp_args.known
    return ['-rtsp_transport', 'tcp', '-stimeout' if '-stimeout' in k else '-timeout', str(ms * 1000),
            '-user_agent' if '-user_agent' in k or '-user-agent' not in k else '-user-agent', 'ipcam-bridge']


ffmpeg_rtsp_args.known = None


def ffmpeg_vsync_args():
    """-fps_mode passthrough з ffmpeg 5.1, раніше -vsync 0"""
    try:
        out = subprocess.run([FFMPEG, '-version'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10, **NOWIN).stdout.decode('utf-8', 'replace')
        m = re.search(r'ffmpeg version\D*(\d+)\.(\d+)', out)
        if m and (int(m.group(1)), int(m.group(2))) < (5, 1):
            return ['-vsync', '0']
    except Exception:
        pass
    return ['-fps_mode', 'passthrough']


def is_key_start(p):
    """Пакет RTP H.264, з якого можна починати відтворення: набір SPS/PPS (STAP-A, SPS) або початок IDR"""
    if len(p) < 14:
        return False
    n = p[12] & 0x1f
    if n in (5, 7, 8):
        return True
    if n == 24:  # STAP-A: перший вкладений NAL
        return len(p) > 15 and (p[15] & 0x1f) in (5, 7, 8)
    if n == 28:  # FU-A: початок фрагмента IDR
        return bool(p[13] & 0x80) and (p[13] & 0x1f) == 5
    return False


def resolve_ip(host):
    try:
        return socket.gethostbyname(host)
    except OSError:
        return ''


def lan_ip(to):
    """Адреса цього сервера в мережі камери: її називають регістраторам, навіть коли сторінку відкрито через VPN. Пакетів не шле"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((to or '192.0.2.1', 9))
        return s.getsockname()[0]
    except OSError:
        return ''
    finally:
        s.close()


# ---------------------------------------------------------------------------------------------- налаштування
class BadInput(Exception):
    pass


CAM_DEF = {'name': '', 'host': '', 'rtsp_port': 554, 'http_port': 80, 'path': 'stream1', 'user': 'admin', 'pass': '', 'on': True,
           'crf': 23, 'preset': 'veryfast', 'maxrate': 8000, 'gop': 2, 'denoise': True, 'height': 0, 'audio': True, 'onvif': True,
           'onvif_port': 0}


def clean_cam(d, old=None):
    """Перевірити поля камери зі сторінки; невідомі поля відкидаються, пароль порожній — лишається старий"""
    c = dict(CAM_DEF)
    c.update({k: v for k, v in (old or {}).items() if k in CAM_DEF})

    def num(k, lo, hi, what):
        if k in d:
            try:
                v = int(d[k])
            except (TypeError, ValueError):
                raise BadInput('%s: потрібне число' % what)
            if not lo <= v <= hi:
                raise BadInput('%s: від %d до %d' % (what, lo, hi))
            c[k] = v

    def text(k, n, what, rx=None):
        if k in d:
            v = str(d[k]).strip()
            if len(v) > n or re.search(r'[\x00-\x1f]', v) or (rx and not re.match(rx, v)):
                raise BadInput('%s: неприпустиме значення' % what)
            c[k] = v
    text('host', 64, 'Адреса камери', r'^[A-Za-z0-9][A-Za-z0-9.-]*$')
    text('name', 48, 'Назва')
    text('user', 32, 'Користувач', r'^[^:/@\s]+$')
    text('path', 64, 'Потік', r'^/?[A-Za-z0-9._/-]+$')
    num('rtsp_port', 1, 65535, 'Порт RTSP')
    num('http_port', 1, 65535, 'Порт веб-меню')
    num('crf', 16, 35, 'Стиснення')
    num('maxrate', 0, 50000, 'Межа швидкості')
    num('gop', 1, 10, 'Ключовий кадр')
    num('height', 0, 2160, 'Висота кадру')
    for k in ('on', 'denoise', 'audio', 'onvif'):
        if k in d:
            c[k] = bool(d[k])
    if 'preset' in d:
        if d['preset'] not in PRESETS:
            raise BadInput('Швидкість кодування: неприпустиме значення')
        c['preset'] = d['preset']
    if d.get('pass'):
        if len(str(d['pass'])) > 64:
            raise BadInput('Пароль задовгий')
        c['pass'] = str(d['pass'])
    c['path'] = c['path'].strip('/') or 'stream1'
    if not c['host']:
        raise BadInput('Вкажіть адресу камери')
    if not c['pass']:
        raise BadInput('Вкажіть пароль камери')
    if not c['name']:
        c['name'] = c['host']
    return c


class Store:
    """data/config.json: запис через тимчасовий файл (збій живлення не лишає половини файлу), права 600"""

    def __init__(self):
        self.file = os.path.join(DATA, 'config.json')
        self.lock = threading.RLock()
        os.makedirs(DATA, exist_ok=True)
        self.d = {'v': 1, 'admin': None, 'secret': secrets.token_hex(32), 'cams': []}
        for f in (self.file, self.file + '.bak'):
            try:
                with open(f, encoding='utf-8') as h:
                    got = json.load(h)
                if isinstance(got, dict) and isinstance(got.get('cams'), list):
                    self.d.update(got)
                    break
            except FileNotFoundError:
                continue
            except (OSError, ValueError) as e:
                log('налаштування %s не читаються (%s)' % (os.path.basename(f), e))
        else:
            self.save()

    def save(self):
        with self.lock:
            tmp = self.file + '.tmp'
            fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, 'w', encoding='utf-8') as h:
                json.dump(self.d, h, ensure_ascii=False, indent=1)
                h.flush()
                os.fsync(h.fileno())
            if os.path.isfile(self.file):
                try:
                    shutil.copy2(self.file, self.file + '.bak')
                except OSError:
                    pass
            os.replace(tmp, self.file)

    def set_admin(self, user, pw):
        salt = secrets.token_bytes(16)
        h = hashlib.pbkdf2_hmac('sha256', pw.encode(), salt, 200000)
        with self.lock:
            self.d['admin'] = {'user': user, 'salt': salt.hex(), 'hash': h.hex()}
            self.save()

    def check_admin(self, user, pw):
        a = self.d.get('admin')
        if not a:
            return False
        h = hashlib.pbkdf2_hmac('sha256', pw.encode(), bytes.fromhex(a['salt']), 200000)
        return hmac.compare_digest(h.hex(), a['hash']) & hmac.compare_digest(user.encode(), a['user'].encode())

    def _sign(self, exp):
        a = self.d.get('admin') or {}
        return hmac.new(bytes.fromhex(self.d['secret']), ('%d|%s' % (exp, a.get('hash', ''))).encode(), 'sha256').hexdigest()

    def token(self):
        exp = int(time.time()) + 30 * 86400
        return '%d.%s' % (exp, self._sign(exp))

    def token_ok(self, t):
        m = re.match(r'^(\d{1,12})\.([0-9a-f]{64})$', t or '')
        return bool(m and self.d.get('admin') and int(m.group(1)) > time.time() and hmac.compare_digest(m.group(2), self._sign(int(m.group(1)))))


# ---------------------------------------------------------------------------------------------- камера: джерело (ffmpeg)
class Camera:
    """Одна камера: ffmpeg тягне її потік і кодує, пакети RTP роздаються всім клієнтам"""
    vsync = None

    def __init__(self, cid, cfg):
        self.id, self.cfg = cid, cfg
        self.ip = ''
        self.lock = threading.Lock()
        self.clients = set()
        self.ready = threading.Event()
        self.wake = threading.Event()   # перервати паузу між спробами
        self.sdp_lines, self.media = [], []
        self.last = {}                  # доріжка -> (seq, ts)
        self.stop = False
        self.no_audio = False
        self.restarts = 0
        self.vbytes = self.vframes = 0
        self.proc = None
        self.state, self.err = ('connect', '') if cfg['on'] else ('off', '')
        self.down_since = time.time()
        self.up_since = 0
        self.rate = (0.0, 0)            # кадр/с, кбіт/с
        self.cpu = None
        self.size = ''
        self.onvif = None
        self.snap = (0, b'')
        self.snap_lock = threading.Lock()

    def log(self, msg):
        log('[%s] %s' % (self.id, msg))

    def start(self):
        if self.cfg['on']:
            threading.Thread(target=self.run, daemon=True).start()
        if self.cfg['on'] and self.cfg['onvif'] and self.cfg['onvif_port']:
            try:
                self.onvif = OnvifServer(self)
                threading.Thread(target=self.onvif.serve_forever, kwargs={'poll_interval': 0.5}, daemon=True).start()
            except OSError as e:
                self.log('ONVIF: порт %d недоступний (%s)' % (self.cfg['onvif_port'], e.strerror))

    def shutdown(self):
        self.stop = True
        self.wake.set()
        self.kill()
        if self.onvif:
            o, self.onvif = self.onvif, None
            o.shutdown()
            o.server_close()
        self._drop_all('камеру змінено або вимкнено')

    def kill(self):
        try:
            if self.proc:
                self.proc.kill()
        except OSError:
            pass

    def restart(self):
        self.wake.set()
        self.kill()

    def serving(self):
        """Чи варто регістратору йти на міст: потік є або зник щойно (короткий перезапуск — не привід тікати)"""
        return self.cfg['on'] and (self.ready.is_set() or (self.state != 'auth' and time.time() - self.down_since < 30))

    def url(self):
        c = self.cfg
        return 'rtsp://%s:%s@%s:%d/%s' % (quote(c['user'], safe=''), quote(c['pass'], safe=''), self.ip or c['host'], c['rtsp_port'], c['path'])

    # --- ffmpeg
    def _alloc_pair(self):
        for _ in range(200):
            port = 20000 + secrets.randbelow(20000) // 2 * 2
            a = b = None
            try:
                a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                a.bind(('127.0.0.1', port))
                b.bind(('127.0.0.1', port + 1))
                a.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
                return port, a, b
            except OSError:
                for s in (a, b):
                    if s:
                        s.close()
        raise RuntimeError('немає вільних портів UDP на 127.0.0.1')

    def _cmd(self, vport, aport, sdp):
        c = self.cfg
        cmd = [FFMPEG, '-nostdin', '-hide_banner', '-loglevel', 'warning'] + ffmpeg_rtsp_args(10000) + [
               '-analyzeduration', '1000000', '-probesize', '1000000', '-i', self.url(), '-map', '0:v:0']
        # На рівних стінах сусідні блоки 8x8 «стрибають» на 4-7 рівнів (грубе стиснення JPEG у камері), і H.264 чесно передає це
        # тремтіння. Згладжування лише в часі: деталі не розмиваються, потік на третину менший (заміряно 19.12.2026).
        vf = ['hqdn3d=0:0:18:20'] if c['denoise'] else []
        if c['height']:
            vf.append("scale=-2:'min(ih,%d)'" % c['height'])
        if vf:
            cmd += ['-vf', ','.join(vf)]
        cmd += ['-c:v', 'libx264', '-preset', c['preset'], '-tune', 'zerolatency', '-pix_fmt', 'yuv420p', '-profile:v', 'main', '-bf', '0',
                '-flags', '+global_header', '-x264-params', 'repeat-headers=1:scenecut=0',
                '-force_key_frames', 'expr:gte(t,n_forced*%d)' % c['gop'], '-crf', str(c['crf'])]
        if c['maxrate'] > 0:
            cmd += ['-maxrate', '%dk' % c['maxrate'], '-bufsize', '%dk' % (c['maxrate'] * 2)]
        cmd += Camera.vsync + ['-f', 'rtp', '-pkt_size', '1200', 'rtp://127.0.0.1:%d' % vport]
        if c['audio'] and not self.no_audio:
            cmd += ['-map', '0:a:0', '-c:a', 'copy', '-f', 'rtp', '-pkt_size', '1200', 'rtp://127.0.0.1:%d' % aport]
        return cmd + ['-sdp_file', sdp]

    @staticmethod
    def _parse_sdp(text):
        head, media, cur = [], [], None
        for ln in text.replace('\r', '').split('\n'):
            if not ln.strip():
                continue
            if ln.startswith('m='):
                kind = ln[2:].split()[0]
                rest = ln.split(None, 3)
                cur = [kind, ['m=%s 0 %s %s' % (kind, rest[2], rest[3] if len(rest) > 3 else '')]]
                media.append(cur)
            elif cur is None:
                if not ln.startswith(('o=', 'c=')):
                    head.append(ln)
            elif ln.startswith('c='):
                continue
            else:
                cur[1].append(ln)
        return head, [(m[0], m[1]) for m in media]

    def run(self):
        backoff = 1
        while not self.stop:
            t0 = time.time()
            res = None
            self.wake.clear()
            try:
                self.ip = resolve_ip(self.cfg['host'])
                res = self._run_once()
            except Exception as e:  # noqa
                self.err = str(e)
                self.log('помилка: %s' % e)
            if self.ready.is_set() or not self.down_since:
                self.down_since = time.time()
            self.ready.clear()
            self.up_since = 0
            self._drop_all('джерело перезапущено')
            if self.stop:
                break
            if res == 'noaudio':  # у камери немає звуку: одразу перезапуск без нього
                continue
            self.no_audio = False  # наступний запуск знову пробує зі звуком (його могли ввімкнути)
            self.restarts += 1
            if res == 'auth':  # невірний пароль: не довбати камеру спробами входу
                self.state, self.err = 'auth', 'камера не приймає користувача або пароль'
                backoff = 60
            else:
                if self.state != 'auth' or res is None:
                    self.state = 'noconn' if self.err else 'connect'
                backoff = 1 if time.time() - t0 > 20 and not self.err else min(max(backoff, 1) * 2, 10)
            self.log('повтор через %d с%s' % (backoff, ' (%s)' % self.err if self.err else ''))
            self.wake.wait(backoff)

    def _run_once(self):
        vport, vs, vc = self._alloc_pair()
        aport, as_, ac = self._alloc_pair()
        socks = {vs: ('v', 0), vc: ('vc', 0), as_: ('a', 1), ac: ('ac', 1)}
        sdpf = os.path.join(tempfile.gettempdir(), 'ipcam-bridge-%d-%s.sdp' % (os.getpid(), self.id))
        try:
            os.remove(sdpf)
        except OSError:
            pass
        self.log('з\'єднуюсь із камерою %s (%s)' % (self.cfg['host'], self.cfg['name']))
        proc = subprocess.Popen(self._cmd(vport, aport, sdpf), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, **NOWIN)
        self.proc = proc
        errs = []

        def drain():
            for raw in iter(proc.stderr.readline, b''):
                s = raw.decode('utf-8', 'replace').strip()
                if s:
                    errs.append(s)
                    del errs[:-30]
                    if 'deprecated pixel format' not in s and not self.stop:
                        self.log('ffmpeg: ' + mask(s)[:200])
        dr = threading.Thread(target=drain, daemon=True)
        dr.start()
        try:
            t0 = time.time()
            while not self.stop and time.time() - t0 < 30 and proc.poll() is None:
                if os.path.isfile(sdpf) and os.path.getsize(sdpf) > 40:
                    time.sleep(0.2)
                    break
                time.sleep(0.2)
            if self.stop:
                return None
            if proc.poll() is not None or not os.path.isfile(sdpf):
                dr.join(1)
                txt = '\n'.join(errs)
                if re.search(r'matches no streams|does not contain any stream', txt) and not self.no_audio and self.cfg['audio']:
                    self.no_audio = True
                    self.log('у камери немає звуку — працюю лише з відео (увімкнуть — підхоплю при наступному перезапуску потоку)')
                    return 'noaudio'
                if '401' in txt or 'nauthorized' in txt:
                    return 'auth'
                self.err = ('камера відмовила у з\'єднанні' if 'refused' in txt else 'камера не відповідає' if
                            re.search(r'timed out|No route|unreachable|Host is down|resolve|Immediate exit', txt) or not txt else
                            'немає потоку: ' + mask(errs[-1])[:120])
                return None
            with open(sdpf, encoding='utf-8', errors='replace') as h:
                head, media = self._parse_sdp(h.read())
            for i, (kind, lines) in enumerate(media):
                lines.append('a=control:trackID=%d' % i)
            # доріжки ffmpeg: відео — порт vport, звук — aport; порядок у SDP збігається (відео, потім звук)
            self.sdp_lines, self.media, self.last = head, media, {}
            self.state, self.err = 'ok', ''
            self.up_since, self.down_since = time.time(), 0
            self.log('потік готовий (%s)' % ', '.join({'video': 'відео', 'audio': 'звук'}.get(k, k) for k, _ in media))
            self.ready.set()
            idle = time.time()
            live = [s for s, (k, tr) in socks.items() if tr < len(media)]
            while not self.stop and proc.poll() is None:
                r, _, _ = select.select(live, [], [], 1.0)
                if not r:
                    if time.time() - idle > 10:
                        self.log('10 с без даних — перезапуск')
                        break
                    continue
                idle = time.time()
                for s in r:
                    kind, tr = socks[s]
                    try:
                        data = s.recv(2048)
                    except OSError:
                        continue
                    self._fan(kind, tr, data)
        finally:
            if self.ready.is_set():
                self.down_since = time.time()
            self.ready.clear()
            try:
                proc.kill()
                proc.wait(timeout=5)
            except Exception:  # noqa
                pass
            for s in socks:
                s.close()
        return None

    def _fan(self, kind, tr, data):
        rtcp = kind.endswith('c')
        if not rtcp and len(data) >= 12:
            if tr == 0:
                self.vbytes += len(data)
                self.vframes += data[1] >> 7  # біт M — останній пакет кадру
            self.last[tr] = (struct.unpack('>H', data[2:4])[0], struct.unpack('>I', data[4:8])[0])
        key = (tr == 0 and not rtcp and is_key_start(data))
        with self.lock:
            cl = list(self.clients)
        for c in cl:
            c.push(tr, rtcp, data, key)

    def _drop_all(self, why):
        with self.lock:
            cl = list(self.clients)
        for c in cl:
            c.close(why)

    def add(self, c):
        with self.lock:
            self.clients.add(c)

    def remove(self, c):
        with self.lock:
            self.clients.discard(c)

    def sdp(self, host):
        lines = ['v=0', 'o=- %d 1 IN IP4 %s' % (int(time.time()), host), 's=IP-camera bridge', 'c=IN IP4 0.0.0.0', 't=0 0']
        lines += [h for h in self.sdp_lines if not h.startswith(('v=', 's=', 't=', 'a=tool'))]
        lines += ['a=control:*', 'a=range:npt=0-']
        for kind, ml in self.media:
            lines += ml
        return '\r\n'.join(lines) + '\r\n'

    def snapshot(self):
        """Кадр для сторінки — із власного потоку моста: камера й її Wi-Fi не навантажуються"""
        with self.snap_lock:
            if time.time() - self.snap[0] < 5:
                return self.snap[1]
            if not self.ready.is_set():
                return b''
            u = 'rtsp://%s:%s@127.0.0.1:%d/%s' % (quote(self.cfg['user'], safe=''), quote(self.cfg['pass'], safe=''), RTSP_PORT, self.id)
            try:
                r = subprocess.run([FFMPEG, '-nostdin', '-loglevel', 'error', '-rtsp_transport', 'tcp', '-i', u, '-frames:v', '1',
                                    '-vf', 'scale=640:-2', '-q:v', '5', '-f', 'image2pipe', '-c:v', 'mjpeg', '-'],
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=12, **NOWIN)
                self.snap = (time.time(), r.stdout)
            except (subprocess.TimeoutExpired, OSError):
                self.snap = (time.time(), b'')
            return self.snap[1]

    def info(self, host):
        c = self.cfg
        with self.lock:
            cl = [x for x in self.clients if x.peer != '127.0.0.1']
        d = {k: c[k] for k in CAM_DEF if k != 'pass'}
        d.update(id=self.id, ip=self.ip, state=self.state if c['on'] else 'off', err=self.err, fps=round(self.rate[0], 1), kbps=self.rate[1],
                 restarts=self.restarts, up=int(time.time() - self.up_since) if self.up_since else 0, cpu=self.cpu,
                 has_audio=any(k == 'audio' for k, _ in self.media), rtsp='rtsp://%s:%d/%s' % (host, RTSP_PORT, self.id),
                 clients=[{'ip': x.peer, 'via_cam': x.via_cam, 'mode': x.mode(), 'sec': int(time.time() - x.t0), 'drops': x.dropped} for x in cl])
        return d


# ---------------------------------------------------------------------------------------------- клієнт RTSP
class Client:
    QMAX = 6 << 20

    def __init__(self, conn, addr, hub):
        self.conn, self.hub = conn, hub
        self.peer = addr[0]
        self.cam = None
        self.via_cam = False  # з'єднання переслала камера (регістратор, що підключений до самої камери)
        self.base = ''
        self.t0 = time.time()
        self.nreq = 0
        self.wlock = threading.Lock()
        self.cv = threading.Condition()
        self.q = collections.deque()
        self.qbytes = 0
        self.tracks = {}
        self.playing = False
        self.need_key = True
        self.dead = False
        self.session = secrets.token_hex(6).upper()
        self.sent = self.dropped = 0
        self.authed = None

    def mode(self):
        return 'TCP' if any(t['mode'] == 'tcp' for t in self.tracks.values()) else 'UDP'

    def log(self, msg):
        if self.peer != '127.0.0.1':  # кадр для сторінки моста — не клієнт
            (self.cam.log if self.cam else log)('%s%s: %s' % (self.peer, ' (через камеру)' if self.via_cam else '', msg))

    # --- черга відправлення
    def push(self, tr, rtcp, data, key):
        if self.dead or not self.playing or tr not in self.tracks:
            return
        if self.need_key and not rtcp:
            if tr == 0 and key:
                self.need_key = False
            else:
                return
        with self.cv:
            if self.qbytes > self.QMAX:  # клієнт не встигає — скидаємо чергу й чекаємо наступний ключовий кадр
                self.q.clear()
                self.qbytes = 0
                self.need_key = True
                self.dropped += 1
                return
            self.q.append((tr, rtcp, data))
            self.qbytes += len(data)
            self.cv.notify()

    def writer(self):
        while not self.dead:
            with self.cv:
                while not self.q and not self.dead:
                    self.cv.wait(1.0)
                # через камеру: збираємо ≤ 40 мс — кілька повних пакетів замість десятка дрібних, менше ефіру камери
                end = time.monotonic() + 0.04
                while self.via_cam and not self.dead and self.qbytes < 8000:
                    left = end - time.monotonic()
                    if left <= 0:
                        break
                    self.cv.wait(left)
                if self.dead:
                    return
                batch, size = [], 0
                while self.q and size < 32768:
                    batch.append(self.q.popleft())
                    size += len(batch[-1][2])
                self.qbytes -= size
            out = []
            try:
                for tr, rtcp, data in batch:
                    t = self.tracks.get(tr)
                    if not t:
                        continue
                    if t['mode'] == 'tcp':
                        out.append(b'$' + bytes([t['rtcp'] if rtcp else t['rtp']]) + struct.pack('>H', len(data)) + data)
                    else:
                        t['sock'].sendto(data, (self.peer, t['crtcp'] if rtcp else t['crtp']))
                    if not rtcp:
                        self.sent += 1
                if out:
                    with self.wlock:
                        self.conn.sendall(b''.join(out))
            except OSError:
                self.close('помилка передачі')
                return

    def close(self, why=''):
        if self.dead:
            return
        self.dead = True
        with self.cv:
            self.cv.notify_all()
        for t in self.tracks.values():
            if t['mode'] == 'udp':
                try:
                    t['sock'].close()
                except OSError:
                    pass
        for f in (lambda: self.conn.shutdown(socket.SHUT_RDWR), self.conn.close):
            try:
                f()
            except OSError:
                pass
        if self.cam:
            self.cam.remove(self)
        if self.playing:
            self.log('перегляд завершено (пакетів %d, пропусків %d%s)' % (self.sent, self.dropped, ', ' + why if why else ''))

    # --- RTSP
    def reply(self, cseq, code, text, headers=None, body=''):
        h = ['RTSP/1.0 %d %s' % (code, text), 'CSeq: %s' % cseq, 'Server: %s/%s' % (REALM, VERSION)] + (headers or [])
        if body:
            h += ['Content-Length: %d' % len(body.encode('utf-8'))]
        with self.wlock:
            self.conn.sendall(('\r\n'.join(h) + '\r\n\r\n' + body).encode('utf-8'))

    def auth_ok(self, method, hdrs):
        """Ім'я й пароль — ті самі, що в камери: регістратор підключається зі своїми збереженими ключами"""
        user, pw = self.cam.cfg['user'], self.cam.cfg['pass']
        a = hdrs.get('authorization', '')
        if a.lower().startswith('basic '):
            try:
                u, _, p = base64.b64decode(a[6:]).partition(b':')
            except Exception:  # noqa
                return False
            return hmac.compare_digest(u, user.encode()) & hmac.compare_digest(p, pw.encode())
        if a.lower().startswith('digest '):
            f = dict((k.lower(), v) for k, v in re.findall(r'(\w+)="?([^",]*)"?', a[7:]))
            if f.get('username') != user or f.get('nonce') != NONCE:
                return False
            ha1 = hashlib.md5(('%s:%s:%s' % (user, REALM, pw)).encode()).hexdigest()
            ha2 = hashlib.md5(('%s:%s' % (method, f.get('uri', ''))).encode()).hexdigest()
            want = hashlib.md5(('%s:%s:%s' % (ha1, f['nonce'], ha2)).encode()).hexdigest()
            return hmac.compare_digest(want.encode(), f.get('response', '').encode())
        return False

    def serve(self):
        threading.Thread(target=self.writer, daemon=True).start()
        buf = b''
        try:
            self.conn.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            self.conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass
        try:
            while not self.dead:
                while buf[:1] == b'$' and len(buf) >= 4:  # кадри «$» від клієнта (звіти RTCP) пропускаємо
                    n = struct.unpack('>H', buf[2:4])[0]
                    if len(buf) < 4 + n:
                        break
                    buf = buf[4 + n:]
                if buf[:1] != b'$' and b'\r\n\r\n' in buf:
                    head, _, rest = buf.partition(b'\r\n\r\n')
                    lines = head.decode('utf-8', 'replace').split('\r\n')
                    hdrs = {}
                    for ln in lines[1:]:
                        if ':' in ln:
                            k, v = ln.split(':', 1)
                            hdrs[k.strip().lower()] = v.strip()
                    cl = hdrs.get('content-length', '0')
                    clen = int(cl) if cl.isdigit() else 0
                    if len(rest) >= clen:
                        buf = rest[clen:]
                        try:
                            self.handle(lines[0], hdrs)
                        except OSError:
                            break  # клієнт закрив з'єднання до відповіді
                        continue
                try:
                    d = self.conn.recv(4096)
                except OSError:
                    break
                if not d:
                    break
                buf += d
                if len(buf) > 65536:
                    break
        finally:
            self.close()

    def handle(self, first, hdrs):
        p = first.split()
        if len(p) < 3:
            return
        method, url = p[0].upper(), p[1]
        cseq = hdrs.get('cseq', '0')
        self.nreq += 1
        m = re.match(r'rtsp://(?:[^/@]*@)?([^/:]+)(?::\d+)?(/[^?]*)?', url, re.I)
        uhost, path = (m.group(1), m.group(2) or '/') if m else ('', url)
        if method == 'OPTIONS':
            # Камера раз на 10 с питає так, чи міст узяв її потік: 404 — не додана, 503 — потоку немає (пароль, зв'язок)
            if path not in ('*', '/'):
                c = self.hub.find(path, uhost, self.peer)
                if not c or not c.cfg['on']:
                    self.reply(cseq, 404, 'Not Found')
                    return
                if not c.serving():
                    self.reply(cseq, 503, 'Service Unavailable')
                    return
            self.reply(cseq, 200, 'OK', ['Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, SET_PARAMETER'])
            return
        if not self.cam:
            c = self.hub.find(path, uhost, self.peer)
            if not c or not c.cfg['on']:
                self.log('%s %s — такої камери на мосту немає або вона вимкнена' % (method, re.sub(r'//[^/@]*@', '//', url)))
                self.reply(cseq, 404, 'Not Found')
                return
            self.cam = c
            self.base = '/' + path.strip('/').split('/')[0]
            self.via_cam = bool(c.ip) and c.ip == self.peer and self.base[1:].lower() != c.id
        if method not in ('GET_PARAMETER', 'SET_PARAMETER'):
            self.log('%s %s' % (method, re.sub(r'//[^/@]*@', '//', url)))
        if self.authed is not self.cam:
            if not self.auth_ok(method, hdrs):
                # чужий nonce — не помилка: Synology після перенаправлення спершу шле відповідь на виклик камери, потім — на наш
                if 'authorization' in hdrs and ('nonce="%s"' % NONCE in hdrs['authorization'] or 'nonce=' not in hdrs['authorization']):
                    self.log('невірне ім\'я або пароль (потрібні ті самі, що в камери)')
                self.reply(cseq, 401, 'Unauthorized', ['WWW-Authenticate: Digest realm="%s", nonce="%s"' % (REALM, NONCE)])
                return
            self.authed = self.cam
        cam = self.cam
        sess = 'Session: ' + self.session
        if method == 'DESCRIBE':
            if not cam.ready.wait(8):
                self.reply(cseq, 503, 'Service Unavailable')
                return
            host = hdrs.get('host') or uhost or '0.0.0.0'
            self.reply(cseq, 200, 'OK', ['Content-Type: application/sdp', 'Content-Base: ' + re.sub(r'//[^/@]*@', '//', url).split('?')[0].rstrip('/') + '/'],
                       cam.sdp(host.split(':')[0]))
        elif method == 'SETUP':
            mt = re.search(r'trackID=(\d+)', url)
            tr = int(mt.group(1)) if mt else 0
            if not cam.ready.is_set() or tr >= len(cam.media):
                self.reply(cseq, 404, 'Not Found')
                return
            tp = hdrs.get('transport', '')
            if 'TCP' in tp.upper():
                mc = re.search(r'interleaved=(\d+)(?:-(\d+))?', tp)
                a = int(mc.group(1)) & 255 if mc else tr * 2
                b = int(mc.group(2)) & 255 if mc and mc.group(2) else a + 1 & 255
                self.tracks[tr] = {'mode': 'tcp', 'rtp': a, 'rtcp': b}
                resp = 'RTP/AVP/TCP;unicast;interleaved=%d-%d' % (a, b)
            else:
                mc = re.search(r'client_port=(\d+)(?:-(\d+))?', tp)
                # переслане камерою з'єднання: UDP пішов би на камеру, а не на регістратор — лише TCP
                # (461 → регістратор повторює SETUP з TCP)
                if not mc or self.via_cam:
                    self.reply(cseq, 461, 'Unsupported Transport')
                    return
                a = int(mc.group(1))
                b = int(mc.group(2)) if mc.group(2) else a + 1
                if not (0 < a < 65536 and 0 < b < 65536):
                    self.reply(cseq, 461, 'Unsupported Transport')
                    return
                us = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                us.bind(('0.0.0.0', 0))
                sp = us.getsockname()[1]
                self.tracks[tr] = {'mode': 'udp', 'sock': us, 'crtp': a, 'crtcp': b}
                resp = 'RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d' % (a, b, sp, sp + 1)
            self.reply(cseq, 200, 'OK', ['Transport: ' + resp, sess + ';timeout=60'])
        elif method == 'PLAY':
            if not self.tracks:
                self.reply(cseq, 455, 'Method Not Valid in This State')
                return
            info = []
            for tr in sorted(self.tracks):
                if tr in cam.last:
                    s, t = cam.last[tr]
                    info.append('url=rtsp://%s%s/trackID=%d;seq=%d;rtptime=%d' % (hdrs.get('host') or uhost, self.base, tr, (s + 1) & 0xffff, t))
            self.reply(cseq, 200, 'OK', [sess, 'Range: npt=0.000-'] + (['RTP-Info: ' + ','.join(info)] if info else []))
            self.need_key = True
            self.playing = True
            cam.add(self)
            self.log('перегляд (%s)' % self.mode())
        elif method == 'PAUSE':
            self.playing = False
            self.reply(cseq, 200, 'OK', [sess])
        elif method in ('GET_PARAMETER', 'SET_PARAMETER'):
            self.reply(cseq, 200, 'OK', [sess])
        elif method == 'TEARDOWN':
            self.reply(cseq, 200, 'OK', [sess])
            self.close('TEARDOWN')
        else:
            self.reply(cseq, 501, 'Not Implemented')


# ---------------------------------------------------------------------------------------------- ONVIF для регістраторів
class HttpServer(ThreadingHTTPServer):
    """Без пошуку імені комп'ютера через DNS: HTTPServer.server_bind кличе socket.getfqdn() між bind і listen, і там, де DNS мовчить
    (часто Mac), сторінка не відповідала до хвилини після запуску. Ім'я сервера мосту не потрібне."""
    daemon_threads = True
    allow_reuse_address = os.name != 'nt'

    def server_bind(self):
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]


class OnvifServer(HttpServer):
    """ONVIF однієї камери на власному порту моста. Регістратор (Hikvision та інші, де є лише ONVIF) додає «камеру» з адресою
    моста й цим портом: описи дає сама камера (запити пересилаються до неї), а адреса потоку — моста. Відео камера віддає один раз —
    мосту, тож її Wi-Fi не навантажується другою копією. Змінити налаштування камери через цей порт не можна: заголовок
    X-Requested-With: ipcam-bridge каже камері відповідати «H.264 + G.711» і нічого не змінювати."""

    def __init__(self, cam):
        self.cam = cam
        HttpServer.__init__(self, ('0.0.0.0', cam.cfg['onvif_port']), OnvifHandler)

    def handle_error(self, request, client_address):
        pass


class OnvifHandler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    server_version = 'ipcam-bridge'
    sys_version = ''
    timeout = 90

    def log_message(self, *a):
        pass

    def out(self, code, body, ctype='text/plain; charset=utf-8', extra=()):
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def menu(self, n):
        """Усе, крім ONVIF, — веб-меню самої камери: відкривається через міст (VPN, Tailscale, інша підмережа), вхід — як у камери.
        Відповіді йдуть шматками: перегляд і звук — нескінченні потоки"""
        cam, c = self.server.cam, self.server.cam.cfg
        self.close_connection = True
        h = {k: v for k, v in self.headers.items() if k.lower() not in ('host', 'connection', 'keep-alive', 'transfer-encoding', 'upgrade', 'te', 'trailer')}
        if h.get('X-Requested-With') == 'ipcam-bridge':
            del h['X-Requested-With']
        # Браузер не розрізняє порти й шле сюди куки всіх служб сервера (моста, Synology, інших камер): камері — лише її власна
        own = 'sid_' + cam.id
        ck = [k for k in h if k.lower() == 'cookie']
        sid = re.search(r'(?:^|;\s*)%s=(\w+)' % own, '; '.join(h.pop(k) for k in ck))
        if sid:
            h['Cookie'] = 'sid=' + sid.group(1)
        h['Connection'] = 'close'
        hc, cut = None, False
        try:
            hc = http.client.HTTPConnection(cam.ip or resolve_ip(c['host']) or c['host'], c['http_port'], timeout=90)  # прошивка пишеться до хвилини
            hc.putrequest(self.command, self.path, skip_accept_encoding=True)
            for k, v in h.items():
                hc.putheader(k, v)
            hc.endheaders()
            while n > 0:
                b = self.rfile.read(min(n, 16384))
                if not b:
                    raise OSError('запит обірвано')
                n -= len(b)
                if not cut:
                    try:
                        hc.send(b)
                    except OSError:
                        cut = True  # камера відповіла раніше (відмова) і закрила приймання: дочитати запит і віддати її відповідь
            r = hc.getresponse()
        except (OSError, http.client.HTTPException) as e:
            if hc:
                hc.close()
            self.out(502, ('Камера %s не відповідає: %s' % (c['host'], e)).encode())
            return
        try:
            self.send_response(r.status, r.reason)
            for k, v in r.getheaders():
                if k.lower() not in ('connection', 'keep-alive', 'transfer-encoding', 'server', 'date'):
                    self.send_header(k, re.sub('^sid=', own + '=', v) if k.lower() == 'set-cookie' else v)
            self.send_header('Connection', 'close')
            self.end_headers()
            while self.command != 'HEAD':
                b = r.read1(65536)
                if not b:
                    break
                self.wfile.write(b)
        except (OSError, http.client.HTTPException):
            pass  # глядач закрив сторінку
        finally:
            hc.close()

    def relay(self):
        cam, c = self.server.cam, self.server.cam.cfg
        n = self.headers.get('Content-Length', '0')
        n = int(n) if n.isdigit() else 0
        if not self.path.startswith('/onvif/'):
            if n > 4 << 20:
                self.close_connection = True
                self.out(413, b'')
            else:
                self.menu(n)
            return
        if n > 65536:
            self.close_connection = True
            self.out(413, b'')
            return
        body = self.rfile.read(n) if n else None
        act = ''
        if body:
            m = re.search(rb'<(?:[\w-]+:)?Body[^>]*>\s*<(?:[\w-]+:)?(\w+)', body)
            act = m.group(1).decode() if m else ''
        ip = cam.ip or resolve_ip(c['host'])
        h = {'X-Requested-With': 'ipcam-bridge', 'Connection': 'close'}
        for k in ('Content-Type', 'SOAPAction', 'Authorization', 'Accept'):
            if self.headers.get(k):
                h[k] = self.headers[k]
        try:
            hc = http.client.HTTPConnection(ip or c['host'], c['http_port'], timeout=75)
            hc.request(self.command, self.path, body, h)
            r = hc.getresponse()
            data = r.read(4 << 20)
            hc.close()
        except (OSError, http.client.HTTPException) as e:
            cam.log('%s: ONVIF %s — камера не відповідає (%s)' % (self.client_address[0], act or self.path, e))
            self.out(502, b'')
            return
        ctype = r.getheader('Content-Type') or 'application/octet-stream'
        if 'xml' in ctype:
            # адреса моста — та, якою його назвав регістратор (через VPN або Tailscale з'єднання приходить із 127.0.0.1)
            me = re.sub(r':\d+$', '', self.headers.get('Host') or '')
            if not re.match(r'^[A-Za-z0-9._-]+$', me):
                me = self.connection.getsockname()[0]
            t = data.decode('utf-8', 'replace')
            # камера може назвати себе не тією адресою, за якою її бачить міст (ім'я, NAT) — змінюються всі посилання на неї
            t = re.sub(r'rtsp://[^/<"\s]+/[^<"\s]*', 'rtsp://%s:%d/%s' % (me, RTSP_PORT, cam.id), t)
            t = re.sub(r'http://[^/<"\s]+(?=/(?:onvif/|snapshot\.jpg))', 'http://%s:%d' % (me, c['onvif_port']), t)
            data = t.encode('utf-8')
        if act == 'GetStreamUri':
            cam.log('%s: ONVIF — %s' % (self.client_address[0], 'видано адресу потоку моста' if r.status == 200 else 'відмова %d (ім\'я/пароль?)' % r.status))
        self.out(r.status, data, ctype, [(k, v) for k, v in r.getheaders() if k.lower() == 'www-authenticate'])

    do_GET = do_POST = do_HEAD = relay


# ---------------------------------------------------------------------------------------------- пошук і перевірка камер
def discover(wait=2.5):
    """Пошук камер ESP32-CAM у мережі: стандартний запит WS-Discovery; камери інших марок не показуються й не опитуються"""
    probe = ('<?xml version="1.0" encoding="UTF-8"?><e:Envelope xmlns:e="http://www.w3.org/2003/05/soap-envelope" '
             'xmlns:w="http://schemas.xmlsoap.org/ws/2004/08/addressing" xmlns:d="http://schemas.xmlsoap.org/ws/2005/04/discovery" '
             'xmlns:dn="http://www.onvif.org/ver10/network/wsdl"><e:Header><w:MessageID>uuid:%s-0000-4000-8000-%s</w:MessageID>'
             '<w:To>urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To><w:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe'
             '</w:Action></e:Header><e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body></e:Envelope>'
             % (secrets.token_hex(4), secrets.token_hex(6))).encode()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
    s.settimeout(0.3)
    found = {}
    try:
        end = time.time() + wait
        sent = 0
        while time.time() < end:
            if sent < 2 and time.time() > end - wait + sent * 0.8:
                s.sendto(probe, ('239.255.255.250', 3702))
                sent += 1
            try:
                d, a = s.recvfrom(16384)
            except socket.timeout:
                continue
            t = d.decode('utf-8', 'replace')
            if 'hardware/ESP32-CAM' not in t:
                continue
            m = re.search(r'XAddrs>\s*http://([^/:<\s]+)(?::(\d+))?', t)
            n = re.search(r'onvif\.org/name/([^\s<]*)', t)
            host = m.group(1) if m else a[0]
            found[host] = {'host': host, 'http_port': int(m.group(2) or 80) if m else 80, 'name': unquote(n.group(1)) if n else host}
    except OSError as e:
        log('пошук камер: %s' % e)
    finally:
        s.close()
    return sorted(found.values(), key=lambda x: x['host'])


def probe_cam(c):
    """Перевірка перед додаванням: чи пускає пароль, що за відео і чи є звук"""
    ip = resolve_ip(c['host'])
    if not ip:
        return {'ok': False, 'err': 'Адресу «%s» не знайдено в мережі' % c['host']}
    u = 'rtsp://%s:%s@%s:%d/%s' % (quote(c['user'], safe=''), quote(c['pass'], safe=''), ip, c['rtsp_port'], c['path'])
    try:
        r = subprocess.run([FFPROBE, '-hide_banner', '-loglevel', 'error'] + ffmpeg_rtsp_args(8000) + ['-show_entries',
                            'stream=codec_type,codec_name,width,height', '-of', 'json', u], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20, **NOWIN)
    except subprocess.TimeoutExpired:
        return {'ok': False, 'err': 'Камера не відповіла за 20 с'}
    err = r.stderr.decode('utf-8', 'replace')
    try:
        st = json.loads(r.stdout.decode() or '{}').get('streams') or []
    except ValueError:
        st = []
    v = next((s for s in st if s.get('codec_type') == 'video'), None)
    a = next((s for s in st if s.get('codec_type') == 'audio'), None)
    if not v:
        return {'ok': False, 'auth': '401' in err, 'err': 'Камера не приймає користувача або пароль' if '401' in err or 'nauthorized' in err else
                'Камера відмовила у з\'єднанні: перевірте адресу й порт' if 'refused' in err else 'Камера не відповідає: перевірте адресу й живлення'
                if re.search(r'timed out|No route|unreachable|Host is down', err) else 'Немає відео: ' + mask(err.strip().split('\n')[-1])[:140]}
    return {'ok': True, 'video': '%s %dx%d' % (v.get('codec_name', '?').upper(), v.get('width', 0), v.get('height', 0)),
            'audio': a.get('codec_name') if a else ''}


# ---------------------------------------------------------------------------------------------- усі камери разом
class Hub:
    def __init__(self, store):
        self.store = store
        self.lock = threading.RLock()
        self.cams = collections.OrderedDict()
        self.t0 = time.time()
        self.load = None
        for e in store.d['cams']:
            try:
                cid = e['id']
                if not re.match(r'^cam\d+$', cid) or cid in self.cams:
                    raise BadInput('невірний номер камери')
                self.cams[cid] = Camera(cid, clean_cam({}, e))
            except (KeyError, BadInput) as x:
                log('камеру з налаштувань пропущено: %s' % x)

    def start(self):
        for c in list(self.cams.values()):
            c.start()
        threading.Thread(target=self.stats, daemon=True).start()

    def find(self, path, uhost, peer):
        """Яка камера потрібна клієнту: /cam3 — за номером; /cam-192.168.1.20 — за адресою камери (так перенаправляє сама камера);
        просто /cam — з'єднання, яке переслала камера, або адреса камери в запиті, або єдина камера моста"""
        seg = path.strip('/').split('/')[0].lower()
        cams = list(self.cams.values())
        for c in cams:
            if seg == c.id:
                return c
        if seg.startswith('cam-'):
            return next((c for c in cams if seg[4:] in (c.ip, c.cfg['host'].lower())), None)
        if seg != 'cam':
            return None
        for a in (peer, uhost.lower()):
            for c in cams:
                if a and a in (c.ip, c.cfg['host'].lower()):
                    return c
        return cams[0] if len(cams) == 1 else None

    def _save(self):
        self.store.d['cams'] = [dict(c.cfg, id=c.id) for c in self.cams.values()]
        self.store.save()

    def put(self, cid, d):
        with self.lock:
            old = self.cams.get(cid) if cid else None
            if cid and not old:
                raise BadInput('Такої камери немає')
            cfg = clean_cam(d, old.cfg if old else None)
            ip = resolve_ip(cfg['host']) or cfg['host']
            for c in self.cams.values():
                if c is not old and (c.ip or c.cfg['host']) == ip and c.cfg['rtsp_port'] == cfg['rtsp_port']:
                    raise BadInput('Камера %s уже додана: «%s»' % (cfg['host'], c.cfg['name']))
            if not old:
                if len(self.cams) >= MAX_CAMS:
                    raise BadInput('Не більше %d камер' % MAX_CAMS)
                n = 1
                while 'cam%d' % n in self.cams:
                    n += 1
                cid = 'cam%d' % n
            if not cfg['onvif_port']:
                busy = {c.cfg['onvif_port'] for c in self.cams.values()}
                cfg['onvif_port'] = next(p for p in range(ONVIF_PORT + int(cid[3:]) - 1, 65535) if p not in busy)
            if old and dict(old.cfg, name='') == dict(cfg, name=''):  # змінено лише назву — потік не переривати
                old.cfg = cfg
                self._save()
                return old
            if old:
                old.shutdown()
            cam = Camera(cid, cfg)
            self.cams[cid] = cam
            self._save()
            cam.start()
            log('[%s] камеру %s: %s (%s)' % (cid, 'змінено' if old else 'додано', cfg['name'], cfg['host']))
            return cam

    def delete(self, cid):
        with self.lock:
            c = self.cams.pop(cid, None)
            if not c:
                raise BadInput('Такої камери немає')
            c.shutdown()
            self._save()
            log('[%s] камеру видалено: %s' % (cid, c.cfg['name']))

    @staticmethod
    def _cpu(pid):
        try:
            with open('/proc/%d/stat' % pid) as h:
                f = h.read().rsplit(')', 1)[1].split()
            return (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')
        except (OSError, IndexError, ValueError):
            return None

    @staticmethod
    def _busy():
        """Процесор усього сервера: (зайнято, усього) у тіках; поза Linux — невідомо"""
        try:
            with open('/proc/stat') as h:
                f = [int(x) for x in h.readline().split()[1:9]]
            return sum(f) - f[3] - f[4], sum(f)
        except (OSError, ValueError, IndexError):
            return 0, 0

    def stats(self):
        """Кожні 5 с — кадр/с, кбіт/с і процесор для сторінки; раз на хвилину — рядок у журнал"""
        prev, minute, tick, busy = {}, {}, 0, self._busy()
        t = time.monotonic()
        while True:
            time.sleep(5)
            now = time.monotonic()
            dt, t = now - t, now
            tick += 1
            for c in list(self.cams.values()):
                pid = c.proc.pid if c.proc else 0
                cur = (c.vframes, c.vbytes, pid, self._cpu(pid) if pid else None)
                p = prev.get(id(c), (c.vframes, c.vbytes, 0, None))
                prev[id(c)] = cur
                f, b = (cur[0] - p[0]) / dt, (cur[1] - p[1]) * 8 / dt / 1000
                old = c.rate
                c.rate = (f if not old[0] or not f else old[0] * 0.5 + f * 0.5, int(b if not old[1] or not b else old[1] * 0.5 + b * 0.5))
                c.cpu = round((cur[3] - p[3]) / dt * 100) if cur[3] is not None and p[3] is not None and cur[2] == p[2] else None
                if tick % 12 == 0 and c.cfg['on']:
                    m = minute.get(id(c), (0, 0, now - 60))
                    minute[id(c)] = (c.vframes, c.vbytes, now)
                    md = max(now - m[2], 1)
                    c.log('стан: клієнтів %d, відео %.1f кадр/с, %d кбіт/с, процесор %s, перезапусків %d'
                          % (len(c.clients), (c.vframes - m[0]) / md, (c.vbytes - m[1]) * 8 / md / 1000, '%d %%' % c.cpu if c.cpu is not None else '—', c.restarts))
            b, a = self._busy()
            if a and busy[1] and a > busy[1]:
                self.load = round((b - busy[0]) / (a - busy[1]) * 100)
            busy = (b, a)


# ---------------------------------------------------------------------------------------------- веб-сторінка
class Web(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    server_version = 'ipcam-bridge'
    sys_version = ''
    timeout = 60
    hub = store = None
    fails = {}  # адреса → (невдалих входів, час останнього)

    def log_message(self, *a):
        pass

    def out(self, code, body, ctype='application/json; charset=utf-8', extra=()):
        if not isinstance(body, bytes):
            body = json.dumps(body, ensure_ascii=False).encode('utf-8')
        self.send_response(code)
        for k, v in (('Content-Type', ctype), ('Content-Length', str(len(body))), ('Cache-Control', 'no-store'), ('X-Content-Type-Options', 'nosniff'),
                     ('X-Frame-Options', 'DENY'), ('Referrer-Policy', 'no-referrer')) + tuple(extra):
            self.send_header(k, v)
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def authed(self):
        m = re.search(r'(?:^|;\s*)bridge=([0-9a-f.]+)', self.headers.get('Cookie') or '')
        return bool(m) and self.store.token_ok(m.group(1))

    def cookie(self, val, age):
        return ('Set-Cookie', 'bridge=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%d' % (val, age))

    def do_GET(self):
        u = urlsplit(self.path)
        p = u.path
        if p in ('/', '/index.html'):
            try:
                with open(os.path.join(HERE, 'page.html'), 'rb') as h:
                    self.out(200, h.read(), 'text/html; charset=utf-8', [('Content-Security-Policy',
                             "default-src 'self'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; img-src 'self' data: blob:")])
            except OSError:
                self.out(500, b'page.html', 'text/plain')
            return
        if p == '/api/info':
            self.out(200, {'service': 'ipcam-bridge', 'ver': VERSION, 'setup': not self.store.d.get('admin'), 'authed': self.authed()})
            return
        if not p.startswith('/api/'):
            self.out(404, {'err': 'Немає такої сторінки'})
            return
        if not self.authed():
            self.out(401, {'err': 'Потрібен вхід'})
            return
        if p == '/api/state':
            host = re.sub(r':\d+$', '', self.headers.get('Host') or '') or self.connection.getsockname()[0]
            cams = [c.info(lan_ip(c.ip) or host) for c in list(self.hub.cams.values())]
            cams.sort(key=lambda c: int(c['id'][3:]))
            self.out(200, {'ver': VERSION, 'host': host, 'lan': lan_ip(next((c.ip for c in list(self.hub.cams.values()) if c.ip), '')) or host,
                           'up': int(time.time() - self.hub.t0), 'cores': os.cpu_count(), 'load': self.hub.load,
                           'rtsp_port': RTSP_PORT, 'presets': PRESETS, 'cams': cams, 'user': self.store.d['admin']['user'], 'upd': self.upd.state()})
        elif p == '/api/log':
            with _log_lock:
                self.out(200, {'log': list(LOG)})
        elif p == '/api/snap':
            c = self.hub.cams.get((parse_qs(u.query).get('id') or [''])[0])
            img = c.snapshot() if c else b''
            if img:
                self.out(200, img, 'image/jpeg')
            else:
                self.out(404, {'err': 'Немає кадру'})
        else:
            self.out(404, {'err': 'Немає такої дії'})

    do_HEAD = do_GET

    def do_POST(self):
        n = self.headers.get('Content-Length', '')
        if not n.isdigit() or int(n) > 16384:
            self.close_connection = True
            self.out(413, {'err': 'Завеликий запит'})
            return
        raw = self.rfile.read(int(n))
        if self.headers.get('X-Requested-With') != 'ipcam-bridge':  # запит зі сторонньої сторінки цього заголовка не має
            self.out(403, {'err': 'Заборонено'})
            return
        try:
            d = json.loads(raw.decode('utf-8') or '{}')
            if not isinstance(d, dict):
                raise ValueError
        except ValueError:
            self.out(400, {'err': 'Невірний запит'})
            return
        try:
            self.action(urlsplit(self.path).path, d)
        except BadInput as e:
            self.out(400, {'err': str(e)})

    def action(self, p, d):
        st, peer = self.store, self.client_address[0]
        if p == '/api/setup':
            if st.d.get('admin'):
                raise BadInput('Пароль уже задано')
            self.new_admin(d)
            log('%s: задано пароль сторінки моста' % peer)
            self.out(200, {'ok': True}, extra=[self.cookie(st.token(), 30 * 86400)])
            return
        if p == '/api/login':
            k, t = self.fails.get(peer, (0, 0))
            if k >= 5 and time.time() - t < 60:
                self.out(429, {'err': 'Забагато спроб. Зачекайте хвилину'})
                return
            if not st.check_admin(str(d.get('user', '')), str(d.get('pass', ''))):
                self.fails[peer] = (k + 1 if time.time() - t < 600 else 1, time.time())
                log('%s: невдалий вхід на сторінку моста' % peer)
                self.out(403, {'err': 'Невірне ім\'я або пароль'})
                return
            self.fails.pop(peer, None)
            self.out(200, {'ok': True}, extra=[self.cookie(st.token(), 30 * 86400)])
            return
        if not self.authed():
            self.out(401, {'err': 'Потрібен вхід'})
            return
        if p == '/api/logout':
            self.out(200, {'ok': True}, extra=[self.cookie('0', 0)])
        elif p == '/api/passwd':
            if not st.check_admin(st.d['admin']['user'], str(d.get('old', ''))):
                raise BadInput('Теперішній пароль невірний')
            self.new_admin(d)
            log('%s: пароль сторінки моста змінено' % peer)
            self.out(200, {'ok': True}, extra=[self.cookie(st.token(), 30 * 86400)])
        elif p == '/api/discover':
            known = {x for c in self.hub.cams.values() for x in (c.ip, c.cfg['host'])}
            self.out(200, {'cams': [dict(c, known=c['host'] in known) for c in discover()]})
        elif p == '/api/probe':
            old = self.hub.cams.get(d.get('id') or '')
            self.out(200, probe_cam(clean_cam(d, old.cfg if old else None)))
        elif p == '/api/cam':
            self.out(200, {'ok': True, 'id': self.hub.put(d.get('id') or '', d).id})
        elif p == '/api/cam/delete':
            self.hub.delete(str(d.get('id')))
            self.out(200, {'ok': True})
        elif p == '/api/update/check':
            self.upd.check()
            self.out(200, self.upd.state())
        elif p == '/api/update/install':
            log('%s: оновити міст з GitHub' % peer)
            self.upd.install()
            self.out(200, {'ok': True})
        elif p == '/api/cam/restart':
            c = self.hub.cams.get(str(d.get('id')))
            if not c:
                raise BadInput('Такої камери немає')
            c.log('перезапуск зі сторінки моста')
            c.restart()
            self.out(200, {'ok': True})
        else:
            self.out(404, {'err': 'Немає такої дії'})

    def new_admin(self, d):
        user, pw = str(d.get('user') or 'admin').strip(), str(d.get('pass') or '')
        if not re.match(r'^[^\s:]{1,32}$', user):
            raise BadInput('Ім\'я користувача: без пробілів, до 32 знаків')
        if not 8 <= len(pw) <= 128:
            raise BadInput('Пароль: щонайменше 8 знаків')
        self.store.set_admin(user, pw)


def ver_key(v):
    return tuple(int(x) for x in re.findall(r'\d+', v)[:4])


def run_newer():
    """На початку запуску: якщо в data/app лежить новіша версія з GitHub — передати роботу їй. Не змогла пропрацювати хвилину п'ять запусків
    поспіль — далі працює встановлена версія (мастер чи повторне встановлення теж нічого не зламають: береться найновіша)."""
    if HERE == APP:
        return
    f, tries = os.path.join(APP, 'bridge.py'), os.path.join(APP, 'tries')
    try:
        with open(f, encoding='utf-8') as h:
            new = re.search(r"^VERSION = '([\d.]+)'", h.read(), re.M).group(1)
        if ver_key(new) <= ver_key(VERSION):
            return
        n = int(open(tries).read()) if os.path.isfile(tries) else 0
        if n >= 5:
            log('версія %s з GitHub не запускається — працюю на встановленій %s' % (new, VERSION))
            return
        with open(tries, 'w') as h:
            h.write(str(n + 1))
    except (OSError, AttributeError, ValueError):
        return
    os.environ['BRIDGE_DATA'], os.environ['BRIDGE_BASE'] = DATA, BASE
    start_py(f)


def start_py(f):
    """Замінити себе іншим файлом програми (з тими самими параметрами запуску)"""
    args = [sys.executable, '-u', f] + sys.argv[1:]
    if os.name == 'nt':  # справжньої заміни процесу у Windows немає
        subprocess.Popen(args, **NOWIN)
        os._exit(0)
    os.execv(sys.executable, args)


class Updater:
    """Оновлення моста з GitHub: latest.json → архів → SHA-256 → пробний запуск → data/app → перезапуск"""

    def __init__(self, hub):
        self.hub, self.lock = hub, threading.Lock()
        self.latest, self.err, self.checked, self.info = '', '', 0, None
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        time.sleep(60)
        if HERE == APP:  # хвилину пропрацювала — версія справна
            try:
                os.remove(os.path.join(APP, 'tries'))
            except OSError:
                pass
        while True:
            ok = self.check()
            time.sleep(86400 if ok else 10800)

    @staticmethod
    def get(path, limit):
        ctx = ssl.create_default_context()
        if not ctx.cert_store_stats().get('x509_ca') and os.path.isfile('/etc/ssl/cert.pem'):  # окремий Python на Mac
            ctx.load_verify_locations('/etc/ssl/cert.pem')
        rq = urllib.request.Request((os.environ.get('BRIDGE_UPD_BASE') or 'https://github.com') + '/' + REPO + '/releases/' + path,
                                    headers={'User-Agent': 'ipcam-bridge/' + VERSION})
        with urllib.request.urlopen(rq, timeout=30, context=ctx if rq.type == 'https' else None) as r:
            d = r.read(limit + 1)
        if len(d) > limit:
            raise ValueError('завеликий файл')
        return d

    def check(self):
        with self.lock:
            try:
                j = json.loads(self.get('latest/download/latest.json', 65536).decode('utf-8'))
                b = j['bridge']
                if not (re.match(r'^[\d.]{1,15}$', b['version']) and re.match(r'^[\w.-]{1,80}$', b['file']) and re.match(r'^[0-9a-f]{64}$', b['sha256'])
                        and re.match(r'^[\d.]{1,15}$', j['version'])):
                    raise ValueError('опис випуску некоректний')
                self.info = dict(b, tag='v' + j['version'])
                if b['version'] != self.latest and ver_key(b['version']) > ver_key(VERSION):
                    log('на GitHub є новіша версія моста %s (зараз %s)' % (b['version'], VERSION))
                self.latest, self.err, self.checked = b['version'], '', int(time.time())
                return True
            except urllib.error.HTTPError as e:
                self.err = 'на GitHub ще немає випусків' if e.code == 404 else 'GitHub відповів %d' % e.code
            except (OSError, ValueError, KeyError, TypeError) as e:
                self.err = 'немає зв\'язку з GitHub (%s)' % (getattr(e, 'reason', None) or e) if isinstance(e, OSError) else 'опис випуску некоректний'
            return False

    def newer(self):
        return bool(self.latest) and ver_key(self.latest) > ver_key(VERSION)

    def state(self):
        return {'latest': self.latest, 'newer': self.newer(), 'err': self.err, 'checked': self.checked, 'page': 'https://github.com/%s/releases/latest' % REPO}

    def install(self):
        if not self.newer():
            raise BadInput('Новішої версії немає')
        with self.lock:
            b, new = self.info, APP + '.new'
            try:
                z = self.get('download/%s/%s' % (b['tag'], b['file']), 4 << 20)
                if hashlib.sha256(z).hexdigest() != b['sha256']:
                    raise BadInput('Контрольна сума архіву не збіглася — оновлення скасовано')
                shutil.rmtree(new, ignore_errors=True)
                os.makedirs(new)
                with zipfile.ZipFile(io.BytesIO(z)) as a:
                    for name in ('bridge.py', 'page.html'):
                        with open(os.path.join(new, name), 'wb') as h:
                            h.write(a.read('ipcam-bridge/' + name))
                r = subprocess.run([sys.executable, os.path.join(new, 'bridge.py'), '--version'], capture_output=True, timeout=30, **NOWIN)
                if r.returncode or r.stdout.decode().strip() != b['version']:
                    raise BadInput('Нова версія не запускається на цьому комп\'ютері — лишаю теперішню')
                shutil.rmtree(APP, ignore_errors=True)
                os.replace(new, APP)
            except (OSError, KeyError, zipfile.BadZipFile, subprocess.SubprocessError) as e:
                raise BadInput('Оновлення не вдалося: %s' % (getattr(e, 'reason', None) or e))
        log('міст оновлено до %s — перезапуск' % b['version'])
        threading.Timer(1.0, self.restart).start()

    def restart(self):
        for c in list(self.hub.cams.values()):
            c.stop = True
            c.kill()
        start_py(BASE)


class WebServer(HttpServer):
    def handle_error(self, request, client_address):
        e = sys.exc_info()[1]
        if not isinstance(e, (ConnectionError, socket.timeout)):
            log('сторінка: помилка %s: %s' % (type(e).__name__, e))


def main():
    try:
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')  # консоль Windows — не UTF-8
    except (AttributeError, ValueError):
        pass
    if '--version' in sys.argv:
        print(VERSION)
        return 0
    run_newer()
    if not shutil.which(FFMPEG):
        print('Не знайдено ffmpeg')
        return 2
    if os.name == 'nt':  # Windows не засинає сам, поки міст працює (екран гасне як звичайно); діє, доки живе цей потік
        import ctypes
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000001)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED
    Camera.vsync = ffmpeg_vsync_args()
    store = Store()
    hub = Hub(store)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    # Windows: SO_REUSEADDR дозволив би двом мостам слухати один порт
    srv.setsockopt(socket.SOL_SOCKET, getattr(socket, 'SO_EXCLUSIVEADDRUSE', socket.SO_REUSEADDR), 1)
    Web.hub, Web.store, Web.upd = hub, store, Updater(hub)
    port = RTSP_PORT
    try:
        srv.bind(('0.0.0.0', RTSP_PORT))
        port = HTTP_PORT
        web = WebServer(('0.0.0.0', HTTP_PORT), Web)
    except OSError as e:
        print('Порт %d недоступний (%s): міст уже запущений? Зупиніть старий і повторіть.' % (port, e.strerror))
        return 1
    srv.listen(64)
    log('міст %s: сторінка — порт %d, потоки RTSP — порт %d, камер %d%s' % (
        VERSION, HTTP_PORT, RTSP_PORT, len(hub.cams), '' if store.d.get('admin') else '. Відкрийте сторінку й задайте пароль'))
    threading.Thread(target=web.serve_forever, kwargs={'poll_interval': 0.5}, daemon=True).start()
    hub.start()

    def bye(*_):
        for c in list(hub.cams.values()):
            c.stop = True
            c.kill()
        os._exit(0)
    signal.signal(signal.SIGINT, bye)
    signal.signal(signal.SIGTERM, bye)
    while True:
        try:
            conn, addr = srv.accept()
        except OSError:
            time.sleep(0.2)
            continue
        threading.Thread(target=Client(conn, addr, hub).serve, daemon=True).start()


if __name__ == '__main__':
    sys.exit(main())
