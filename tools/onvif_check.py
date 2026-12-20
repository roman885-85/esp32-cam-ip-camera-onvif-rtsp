#!/usr/bin/env python3
"""Перевірка ONVIF камери «сирими» SOAP-запитами з WS-Security (як роблять регістратори).
Запуск: python3 tools/onvif_check.py http://127.0.0.1:8080 admin пароль
Перед запуском увімкніть у камері «Регістратор може змінювати відео» і «H.264 для регістратора» (onvif_set, onvif_h264) — інакше
перевірки зміни енкодера й H.264 (які за замовчуванням вимкнені, щоб регістратор не псував налаштування) не пройдуть."""
import base64, datetime, hashlib, os, sys, urllib.request, urllib.error
import xml.etree.ElementTree as ET

BASE, USER, PASS = sys.argv[1], sys.argv[2], sys.argv[3]
NS = {'s': 'http://www.w3.org/2003/05/soap-envelope', 'tds': 'http://www.onvif.org/ver10/device/wsdl',
      'trt': 'http://www.onvif.org/ver10/media/wsdl', 'tt': 'http://www.onvif.org/ver10/schema',
      'timg': 'http://www.onvif.org/ver20/imaging/wsdl'}
ok_count = fail_count = 0


def wsse(user, pw):
    nonce = os.urandom(16)
    created = datetime.datetime.now(datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
    digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + pw.encode()).digest()).decode()
    return ('<s:Header><Security s:mustUnderstand="1" xmlns="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd">'
            '<UsernameToken><Username>%s</Username><Password Type="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest">%s</Password>'
            '<Nonce EncodingType="http://docs.oasis-open.org/wss/2004/01/oasis-200401-soap-message-security-1.0#Base64Binary">%s</Nonce>'
            '<Created xmlns="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd">%s</Created>'
            '</UsernameToken></Security></s:Header>') % (user, digest, base64.b64encode(nonce).decode(), created)


def call(path, body, auth=True, pw=None):
    env = ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
           'xmlns:tds="http://www.onvif.org/ver10/device/wsdl" xmlns:trt="http://www.onvif.org/ver10/media/wsdl" '
           'xmlns:tt="http://www.onvif.org/ver10/schema" xmlns:timg="http://www.onvif.org/ver20/imaging/wsdl">'
           + (wsse(USER, pw or PASS) if auth else '') + '<s:Body>' + body + '</s:Body></s:Envelope>')
    req = urllib.request.Request(BASE + path, env.encode(), {'Content-Type': 'application/soap+xml; charset=utf-8'})
    try:
        r = urllib.request.urlopen(req, timeout=10)
        code, data = r.status, r.read()
    except urllib.error.HTTPError as e:
        code, data = e.code, e.read()
    return code, ET.fromstring(data)


def check(name, cond, info=''):
    global ok_count, fail_count
    if cond:
        ok_count += 1
        print('  ✔', name, info)
    else:
        fail_count += 1
        print('  ✘', name, info)


D, M, I = '/onvif/device_service', '/onvif/media_service', '/onvif/imaging_service'
code, x = call(D, '<tds:GetSystemDateAndTime/>', auth=False)
check('GetSystemDateAndTime без пароля', code == 200 and x.find('.//tt:UTCDateTime', NS) is not None)
code, x = call(D, '<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>', auth=False)
xaddrs = [e.text for e in x.findall('.//tt:XAddr', NS)]
check('GetCapabilities', code == 200 and len(xaddrs) >= 3, str(xaddrs))
code, x = call(D, '<tds:GetServices><tds:IncludeCapability>false</tds:IncludeCapability></tds:GetServices>', auth=False)
check('GetServices', code == 200 and len(x.findall('.//tds:Service', NS)) >= 3)
code, x = call(D, '<tds:GetDeviceInformation/>', auth=False)
check('GetDeviceInformation без пароля → відмова', code in (400, 401), 'HTTP %d' % code)
code, x = call(D, '<tds:GetDeviceInformation/>', pw='wrong')
check('Невірний пароль → відмова', code in (400, 401), 'HTTP %d' % code)
code, x = call(D, '<tds:GetDeviceInformation/>')
check('GetDeviceInformation', code == 200 and x.find('.//tds:Model', NS) is not None,
      '%s / %s / %s' % tuple((x.find('.//tds:' + k, NS).text if x.find('.//tds:' + k, NS) is not None else '?') for k in ('Manufacturer', 'Model', 'FirmwareVersion')))
code, x = call(D, '<tds:GetScopes/>')
check('GetScopes', code == 200 and len(x.findall('.//tt:ScopeItem', NS)) >= 3)
code, x = call(D, '<tds:GetNetworkInterfaces/>')
check('GetNetworkInterfaces', code == 200 and x.find('.//tt:HwAddress', NS) is not None)
code, x = call(D, '<tds:GetHostname/>')
check('GetHostname', code == 200)
code, x = call(D, '<tds:GetUsers/>')
check('GetUsers', code == 200)
code, x = call(M, '<trt:GetProfiles/>')
profs = [p.get('token') for p in x.findall('.//trt:Profiles', NS)]
check('GetProfiles', code == 200 and len(profs) == 2, str(profs))
for p in profs:
    code, x = call(M, '<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup><trt:ProfileToken>%s</trt:ProfileToken></trt:GetStreamUri>' % p)
    uri = x.find('.//tt:Uri', NS)
    check('GetStreamUri ' + p, code == 200 and uri is not None and uri.text.startswith('rtsp://'), uri.text if uri is not None else '')
    code, x = call(M, '<trt:GetSnapshotUri><trt:ProfileToken>%s</trt:ProfileToken></trt:GetSnapshotUri>' % p)
    uri = x.find('.//tt:Uri', NS)
    check('GetSnapshotUri ' + p, code == 200 and uri is not None, uri.text if uri is not None else '')
code, x = call(M, '<trt:GetVideoEncoderConfigurations/>')
vec = x.findall('.//trt:Configurations', NS)
check('GetVideoEncoderConfigurations', code == 200 and len(vec) >= 1)
code, x = call(M, '<trt:GetVideoEncoderConfigurationOptions><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfigurationOptions>')
res = ['%sx%s' % (r.find('tt:Width', NS).text, r.find('tt:Height', NS).text) for r in x.findall('.//tt:ResolutionsAvailable', NS)]
check('GetVideoEncoderConfigurationOptions', code == 200 and res, ' '.join(res))
code, x = call(M, '<trt:GetVideoSources/>')
check('GetVideoSources', code == 200 and x.find('.//trt:VideoSources', NS) is not None)
code, x = call(M, '<trt:GetAudioEncoderConfigurations/>')
enc = x.find('.//tt:Encoding', NS)
check('GetAudioEncoderConfigurations', code == 200 and enc is not None, enc.text if enc is not None else '')
code, x = call(I, '<timg:GetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetImagingSettings>')
b = x.find('.//tt:Brightness', NS)
check('GetImagingSettings', code == 200 and b is not None, 'яскравість %s' % (b.text if b is not None else '?'))
code, x = call(I, '<timg:GetOptions><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetOptions>')
check('Imaging GetOptions', code == 200 and x.find('.//tt:Brightness', NS) is not None)
code, x = call(I, '<timg:SetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken><timg:ImagingSettings>'
                  '<tt:Brightness>100</tt:Brightness><tt:Contrast>0</tt:Contrast></timg:ImagingSettings><timg:ForcePersistence>false</timg:ForcePersistence></timg:SetImagingSettings>')
check('SetImagingSettings', code == 200)
code, x = call(I, '<timg:GetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetImagingSettings>')
b, c = x.find('.//tt:Brightness', NS), x.find('.//tt:Contrast', NS)
check('Налаштування застосовано', b is not None and float(b.text) == 100 and float(c.text) == 0, 'яскравість %s, контраст %s' % (b.text, c.text))
code, x = call(I, '<timg:SetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken><timg:ImagingSettings>'
                  '<tt:Brightness>66.7</tt:Brightness><tt:Contrast>50</tt:Contrast></timg:ImagingSettings><timg:ForcePersistence>false</timg:ForcePersistence></timg:SetImagingSettings>')
check('SetImagingSettings назад', code == 200)
# Пріоритет експозиції (ONVIF Exposure.Priority) ↔ межа підсилення
code, x = call(I, '<timg:GetOptions><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetOptions>')
check('Exposure Priority у GetOptions', [p.text for p in x.findall('.//tt:Exposure/tt:Priority', NS)] == ['LowNoise', 'FrameRate'])
def prio():
    c, xx = call(I, '<timg:GetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetImagingSettings>')
    p = xx.find('.//tt:Exposure/tt:Priority', NS)
    return None if p is None else p.text
p0 = prio()
for want in ('LowNoise', 'FrameRate'):
    c, _ = call(I, '<timg:SetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken><timg:ImagingSettings><tt:Exposure>'
                   '<tt:Mode>AUTO</tt:Mode><tt:Priority>%s</tt:Priority></tt:Exposure></timg:ImagingSettings><timg:ForcePersistence>false</timg:ForcePersistence></timg:SetImagingSettings>' % want)
    check('Exposure Priority %s застосовано' % want, c == 200 and prio() == want, str(prio()))
# Поворот / віддзеркалення (Media: VideoSourceConfiguration.Extension.Rotate) — «Дзеркало/Переворот/Поворот» у Synology
code, x = call(M, '<trt:GetServiceCapabilities/>')
caps = x.find('.//trt:Capabilities', NS)
check('Media: Rotation="true"', caps is not None and caps.get('Rotation') == 'true')
code, x = call(M, '<trt:GetVideoSourceConfigurationOptions/>')
ro = x.find('.//tt:Extension/tt:Rotate', NS)
check('VideoSourceConfigurationOptions: Rotate + Mirror', ro is not None and ro.get('Mirror') == 'true' and
      [i.text for i in ro.findall('.//tt:Items', NS)] == ['0', '180'] and [m.text for m in ro.findall('tt:Mode', NS)] == ['OFF', 'ON'])
def rotate_state():
    c, xx = call(M, '<trt:GetVideoSourceConfiguration><trt:ConfigurationToken>VSC_1</trt:ConfigurationToken></trt:GetVideoSourceConfiguration>')
    r = xx.find('.//tt:Rotate', NS)
    return None if r is None else (r.find('tt:Mode', NS).text, getattr(r.find('tt:Degree', NS), 'text', None), r.get('Mirror'))
def set_rotate(mode, deg, mirror):
    return call(M, '<trt:SetVideoSourceConfiguration><trt:Configuration token="VSC_1"><tt:Name>VideoSource</tt:Name><tt:UseCount>2</tt:UseCount>'
                   '<tt:SourceToken>VS_1</tt:SourceToken><tt:Bounds x="0" y="0" width="640" height="480"/><tt:Extension>'
                   '<tt:Rotate Mirror="%s"><tt:Mode>%s</tt:Mode>%s</tt:Rotate></tt:Extension></trt:Configuration>'
                   '<trt:ForcePersistence>false</trt:ForcePersistence></trt:SetVideoSourceConfiguration>' % (mirror, mode, ('<tt:Degree>%d</tt:Degree>' % deg) if deg is not None else ''))[0]
orig = rotate_state()
check('GetVideoSourceConfiguration: Rotate', orig is not None, str(orig))
for mode, deg, mir, want in [('OFF', None, 'false', ('OFF', None, 'false')), ('OFF', None, 'true', ('OFF', None, 'true')),
                             ('ON', 180, 'false', ('ON', '180', 'false')), ('ON', 180, 'true', ('ON', '180', 'true')),
                             ('ON', None, 'false', ('ON', '180', 'false'))]:
    c = set_rotate(mode, deg, mir)
    check('SetVideoSourceConfiguration %s %s mirror=%s' % (mode, deg, mir), c == 200 and rotate_state() == want, str(rotate_state()))
c = set_rotate('ON', 90, 'false')
check('Поворот 90° → помилка', c != 200)
if orig:
    set_rotate(orig[0], int(orig[1]) if orig[1] else None, orig[2])
code, x = call(I, '<timg:GetOptions><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetOptions>')
modes = [m.text for m in x.findall('.//tt:IrCutFilterModes', NS)]
check('День/ніч (IrCutFilter) у GetOptions', modes == ['ON', 'OFF', 'AUTO'], ' '.join(modes))
def ircut():
    code, x = call(I, '<timg:GetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken></timg:GetImagingSettings>')
    e = x.find('.//tt:IrCutFilter', NS)
    return e.text if e is not None else None
before = ircut()
for mode in ('OFF', 'ON', before or 'AUTO'):
    code, x = call(I, '<timg:SetImagingSettings><timg:VideoSourceToken>VideoSource_1</timg:VideoSourceToken><timg:ImagingSettings>'
                      '<tt:IrCutFilter>%s</tt:IrCutFilter></timg:ImagingSettings><timg:ForcePersistence>false</timg:ForcePersistence>'
                      '</timg:SetImagingSettings>' % mode)
    now = ircut()
    check('Ліхтарик з регістратора: IrCutFilter %s' % mode, code == 200 and now == mode,
          {'OFF': '(ніч — ліхтарик увімкнено)', 'ON': '(день — вимкнено)', 'AUTO': '(авто — у темряві)'}[mode])
code, x = call(M, '<trt:SetVideoEncoderConfiguration><trt:Configuration token="VEC_1"><tt:Name>MainStream</tt:Name><tt:UseCount>1</tt:UseCount>'
                  '<tt:Encoding>JPEG</tt:Encoding><tt:Resolution><tt:Width>800</tt:Width><tt:Height>600</tt:Height></tt:Resolution>'
                  '<tt:Quality>80</tt:Quality><tt:RateControl><tt:FrameRateLimit>10</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>4000</tt:BitrateLimit></tt:RateControl>'
                  '<tt:SessionTimeout>PT60S</tt:SessionTimeout></trt:Configuration><trt:ForcePersistence>false</trt:ForcePersistence></trt:SetVideoEncoderConfiguration>')
check('SetVideoEncoderConfiguration 800×600 10 кадр/с', code == 200)
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
w, h, fr = x.find('.//tt:Width', NS), x.find('.//tt:Height', NS), x.find('.//tt:FrameRateLimit', NS)
check('Енкодер змінено', w is not None and w.text == '800' and h.text == '600' and fr.text == '10', '%s×%s %s' % (w.text, h.text, fr.text))
# H.264 (власний кодер): варіанти, перемикання з регістратора, назад на JPEG
code, x = call(M, '<trt:GetVideoEncoderConfigurationOptions><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfigurationOptions>')
h = x.find('.//tt:H264', NS)
hres = ['%sx%s' % (r.find('tt:Width', NS).text, r.find('tt:Height', NS).text) for r in h.findall('tt:ResolutionsAvailable', NS)] if h is not None else []
area = lambda t: int(t.split('x')[0]) * int(t.split('x')[1])
check('Варіанти H.264 (Baseline, 96×96 … 320×240 за площею — лише від 5 кадр/с на власному кодері)', h is not None and h.find('tt:H264ProfilesSupported', NS).text == 'Baseline' and len(hres) == 7 and '320x240' in hres and '320x320' not in hres and '640x480' not in hres and hres == sorted(hres, key=area), ' '.join(hres))
br = x.find('.//tt:Extension/tt:H264/tt:BitrateRange/tt:Max', NS)
check('H.264: BitrateRange в Extension (керування швидкістю передачі в Synology)', br is not None and br.text == '8000', br.text if br is not None else '—')
def set_vec(enc, w, hh, fps, extra=''):
    return call(M, '<trt:SetVideoEncoderConfiguration><trt:Configuration token="VEC_1"><tt:Name>MainStream</tt:Name><tt:UseCount>1</tt:UseCount>'
                   '<tt:Encoding>%s</tt:Encoding><tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution>'
                   '<tt:Quality>50</tt:Quality><tt:RateControl><tt:FrameRateLimit>%d</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>1500</tt:BitrateLimit></tt:RateControl>'
                   '%s<tt:SessionTimeout>PT60S</tt:SessionTimeout></trt:Configuration><trt:ForcePersistence>false</trt:ForcePersistence></trt:SetVideoEncoderConfiguration>' % (enc, w, hh, fps, extra))
code, x = set_vec('H264', 320, 240, 10, '<tt:H264><tt:GovLength>20</tt:GovLength><tt:H264Profile>Baseline</tt:H264Profile></tt:H264>')
check('SetVideoEncoderConfiguration H264 320×240 10 кадр/с, GovLength 20', code == 200)
for tok in ('VEC_1', 'VEC_2'):
    code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>%s</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>' % tok)
    e, g, br, w = x.find('.//tt:Encoding', NS), x.find('.//tt:GovLength', NS), x.find('.//tt:BitrateLimit', NS), x.find('.//tt:Width', NS)
    check('%s після перемикання: H264' % tok, e is not None and e.text == 'H264' and g is not None and g.text == '20' and br.text == '1500' and w.text == '320',
          '%s, GovLength %s, %s кбіт/с, ширина %s' % (e.text if e is not None else '?', g.text if g is not None else '?', br.text, w.text))
code, x = set_vec('H264', 640, 480, 10)
code2, x2 = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
w = x2.find('.//tt:Width', NS)
check('H264 640×480 (менше 5 кадр/с на кодері плати) → найближчий придатний 320×240', code == 200 and w is not None and w.text == '320', w.text if w is not None else '?')
code, x = set_vec('H264', 1600, 1200, 10)
check('H264 1600×1200 відхилено (більше за межу кодера)', code == 400)
code, x = set_vec('JPEG', 800, 600, 10)
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
check('Назад на JPEG', e is not None and e.text == 'JPEG' and x.find('.//tt:H264', NS) is None)
# H.264 вимкнено («H.264 для регістратора»): запит H264 320×320 (так робить Synology після вибору H.264) не має чіпати ні кодек, ні розмір
def api_cfg(js):
    rq = urllib.request.Request(BASE + '/api/config', data=js.encode(), method='POST', headers={
        'Content-Type': 'application/json', 'X-Requested-With': 'ipcam',
        'Authorization': 'Basic ' + base64.b64encode((USER + ':' + PASS).encode()).decode()})
    return urllib.request.urlopen(rq, timeout=10).status
api_cfg('{"onvif_h264":false}')
code, x = set_vec('H264', 320, 320, 10)
code2, x2 = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e, w = x2.find('.//tt:Encoding', NS), x2.find('.//tt:Width', NS)
check('H.264 вимкнено: запит H264 320×320 нічого не змінює (лишається JPEG 800)', code == 200 and e is not None and e.text == 'JPEG' and w is not None and w.text == '800',
      '%s, ширина %s' % (e.text if e is not None else '?', w.text if w is not None else '?'))
code, x = call(M, '<trt:GetVideoEncoderConfigurationOptions><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfigurationOptions>')
check('H.264 вимкнено: у можливостях лише JPEG (Synology не ховає MJPEG)', code == 200 and x.find('.//tt:H264', NS) is None and x.find('.//tt:JPEG', NS) is not None)
api_cfg('{"onvif_h264":true}')
# Режим ретранслятора (bridge/): камера лишається MJPEG, а ONVIF каже «H.264, потік на ретрансляторі» (Synology тоді дає звук з H.264)
def api_get():
    import json
    rq = urllib.request.Request(BASE + '/api/config', headers={'Authorization': 'Basic ' + base64.b64encode((USER + ':' + PASS).encode()).decode()})
    return json.loads(urllib.request.urlopen(rq, timeout=10).read())
def api_status():
    import json
    rq = urllib.request.Request(BASE + '/api/status', headers={'Authorization': 'Basic ' + base64.b64encode((USER + ':' + PASS).encode()).decode()})
    return json.loads(urllib.request.urlopen(rq, timeout=10).read())
def api_log():
    rq = urllib.request.Request(BASE + '/api/log', headers={'Authorization': 'Basic ' + base64.b64encode((USER + ':' + PASS).encode()).decode()})
    return urllib.request.urlopen(rq, timeout=10).read().decode('utf-8', 'replace')
def stream_uri(tok):
    code, x = call(M, '<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup>'
                      '<trt:ProfileToken>%s</trt:ProfileToken></trt:GetStreamUri>' % tok)
    u = x.find('.//tt:Uri', NS)
    return u.text if code == 200 and u is not None else None
# Ретранслятор-заглушка: TCP-порт, що приймає з'єднання (камера перевіряє, чи міст живий)
import socket as _so, threading as _th, time as _tm
class FakeRelay:
    def __init__(self, port):
        self.port, self.sk, self.code, self.asked = port, None, 200, ''
    def start(self):
        self.sk = _so.socket(); self.sk.setsockopt(_so.SOL_SOCKET, _so.SO_REUSEADDR, 1)
        self.sk.bind(('127.0.0.1', self.port)); self.sk.listen(8)
        def run(sk):
            while True:
                try:
                    c, _ = sk.accept()
                except OSError:
                    return
                try:
                    c.settimeout(1)
                    self.asked = c.recv(1024).decode('latin1').split('\r\n')[0]
                    c.sendall(b'RTSP/1.0 %d X\r\nCSeq: 1\r\n\r\n' % self.code)
                except OSError:
                    pass
                c.close()
        _th.Thread(target=run, args=(self.sk,), daemon=True).start()
    def stop(self):
        self.sk.close()
RP = 18799
fake = FakeRelay(RP); fake.start()
set_vec('JPEG', 800, 600, 10)
api_cfg('{"relay_on":true,"relay_host":"127.0.0.1:%d","relay_clients":"192.168.1.50, 127.0.0.1"}' % RP)
_tm.sleep(2.5)  # камера перевіряє міст раз на 10 с, після ввімкнення — одразу
check('Ретранслятор: стан у /api/status — міст відповідає (relay = 1)', api_status().get('relay') == 1, str(api_status().get('relay')))
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e, w, hp = x.find('.//tt:Encoding', NS), x.find('.//tt:Width', NS), x.find('.//tt:H264Profile', NS)
check('Ретранслятор: регістратору зі списку ONVIF показує H264 (Main) на поточній роздільності камери', code == 200 and e is not None and e.text == 'H264' and w is not None and w.text == '800' and hp is not None and hp.text == 'Main',
      '%s %s %s' % (e.text if e is not None else '?', w.text if w is not None else '?', hp.text if hp is not None else '?'))
code, x = call(M, '<trt:GetVideoEncoderConfigurationOptions><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfigurationOptions>')
h = x.find('.//tt:H264', NS)
hres = ['%sx%s' % (r.find('tt:Width', NS).text, r.find('tt:Height', NS).text) for r in h.findall('tt:ResolutionsAvailable', NS)] if h is not None else []
check('Ретранслятор: у можливостях H264 усі HD-розміри камери (1920×1080 тощо) і більше нічого, що камера не віддасть', h is not None and '1920x1080' in hres and '1280x720' in hres and len(hres) >= 10 and x.find('.//tt:Extension/tt:H264', NS) is None, ' '.join(hres))
# Synology бере з адреси потоку лише порт і шлях, а хост підставляє адресою камери — тому в ONVIF стоїть адреса САМОЇ камери, а /cam камера перенаправляє (302) на ретранслятор
check('Ретранслятор: GetStreamUri обох профілів — адреса камери і шлях /cam', all((stream_uri(t) or '').startswith('rtsp://') and (stream_uri(t) or '').endswith('/cam') and str(RP) not in stream_uri(t) for t in profs), str([stream_uri(t) for t in profs]))
def rtsp_describe(path, ua=''):
    if len(sys.argv) < 5:
        return None
    sk = _so.create_connection(('127.0.0.1', int(sys.argv[4])), timeout=5)
    sk.sendall(('DESCRIBE rtsp://127.0.0.1:%s%s RTSP/1.0\r\nCSeq: 1\r\n%sAccept: application/sdp\r\n\r\n' % (sys.argv[4], path, ('User-Agent: %s\r\n' % ua) if ua else '')).encode())
    data = b''
    try:
        while b'\r\n\r\n' not in data:
            d = sk.recv(4096)
            if not d:
                break
            data += d
    finally:
        sk.close()
    return data.decode('latin1')
LOC = 'Location: rtsp://127.0.0.1:%d/cam-127.0.0.1\r\n' % RP
if len(sys.argv) >= 5:
    api_cfg('{"rtsp_auth":false}')
    r = rtsp_describe('/cam')
    check('Ретранслятор: регістратор зі списку — RTSP /cam → 302 на ретранслятор', r.startswith('RTSP/1.0 302') and LOC in r, r.split('\r\n')[0] + ' | ' + ' '.join(l for l in r.split('\r\n') if l.startswith('Location')))
    r = rtsp_describe('/stream1')
    check('Ретранслятор: звичайний потік /stream1 (його тягне сам ретранслятор) не перенаправляється', r.startswith('RTSP/1.0 200') and 'Location' not in r, r.split('\r\n')[0])
    r = rtsp_describe('/cam', 'ipcam-bridge')
    check('Міст на одному комп\'ютері з регістратором: сам міст (User-Agent) не перенаправляється', r.startswith('RTSP/1.0 200') and 'Location' not in r, r.split('\r\n')[0])
check('Міст: камера питає саме про свій потік (OPTIONS …/cam-<адреса>)', fake.asked.startswith('OPTIONS ') and '/cam-127.0.0.1 ' in fake.asked, fake.asked)
# Міст живий, але камери на ньому немає (404) або її потоку він не отримує (503): напряму, причина — у /api/status
for c_ in (404, 503):
    fake.code = c_
    api_cfg('{"relay_on":false}')
    _tm.sleep(2.5)  # вимкнення помічає потік RTSP (раз на 2 с), тоді після ввімкнення перевірка — одразу
    api_cfg('{"relay_on":true}')
    _tm.sleep(2.5)
    st = api_status()
    check('Міст відповідає %d: регістратори — напряму, причина у /api/status' % c_, st.get('relay') == 0 and st.get('relay_code') == c_ and (stream_uri(profs[0]) or '').endswith('/stream1'),
          'relay %s, relay_code %s, %s' % (st.get('relay'), st.get('relay_code'), stream_uri(profs[0])))
fake.code = 200
_tm.sleep(11)
check('Міст отримав потік (200): знову через нього', api_status().get('relay') == 1 and (stream_uri(profs[0]) or '').endswith('/cam'), '%s %s' % (api_status().get('relay'), stream_uri(profs[0])))
# Регістратор НЕ зі списку (напр. Hikvision): камера як є — JPEG в ONVIF, /cam напряму
api_cfg('{"relay_clients":"192.168.1.50"}')
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
check('Ретранслятор: регістратор не зі списку бачить правду — JPEG і потік камери /stream1', e is not None and e.text == 'JPEG' and (stream_uri(profs[0]) or '').endswith('/stream1'), '%s %s' % (e.text if e is not None else '?', stream_uri(profs[0])))
if len(sys.argv) >= 5:
    r = rtsp_describe('/cam', 'HIKVISION player NVR V4.30.210')
    check('Ретранслятор: клієнт не зі списку на /cam отримує потік камери напряму (200, без Location)', r.startswith('RTSP/1.0 200') and 'Location' not in r, r.split('\r\n')[0])
# Потік камери бере якийсь міст, але в налаштуваннях — адреса іншого, вимкненого (19.12: міст перенесли на сервер, адресу не змінили):
# камера не має вважати вимкнений живим і відсилати регістратори в нікуди
import shutil as _sh, subprocess as _sp
if len(sys.argv) >= 5 and _sh.which('ffmpeg'):
    pulling = [True, None]
    def puller():  # як справжній міст: обірвали — підключається знову (зміна адреси моста перепідключає всіх)
        while pulling[0]:
            pulling[1] = _sp.Popen(['ffmpeg', '-v', 'quiet', '-nostdin', '-user_agent', 'ipcam-bridge', '-rtsp_transport', 'tcp',
                                    '-i', 'rtsp://127.0.0.1:%s/stream1' % sys.argv[4], '-c', 'copy', '-f', 'null', '-'])
            pulling[1].wait()
            _tm.sleep(0.3)
    _th.Thread(target=puller, daemon=True).start()
    _tm.sleep(3)
    api_cfg('{"relay_host":"192.0.2.1:%d"}' % RP)  # адреса для прикладів (RFC 5737): мовчить, як вимкнений комп'ютер
    _tm.sleep(14)
    check('Міст з налаштувань вимкнено, а потік бере інший міст: стан — не відповідає', api_status().get('relay') == 0, str(api_status().get('relay')))
    pulling[0] = False
    pulling[1].kill()
    api_cfg('{"relay_host":"127.0.0.1:%d"}' % RP)
    _tm.sleep(11)
# Міст вимкнено: усім — напряму, ONVIF — правда (JPEG); міст повернувся — знову через нього
api_cfg('{"relay_clients":"127.0.0.1"}')
fake.stop()
_tm.sleep(3.5)
if len(sys.argv) >= 5:
    r = rtsp_describe('/cam')
    check('Ретранслятор не відповідає: /cam віддається напряму (200), а не 302 «в нікуди»', r.startswith('RTSP/1.0 200') and 'Location' not in r, r.split('\r\n')[0])
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
check('Ретранслятор не відповідає: ONVIF — JPEG, /api/status relay = 0', e is not None and e.text == 'JPEG' and api_status().get('relay') == 0, '%s, relay %s' % (e.text if e is not None else '?', api_status().get('relay')))
fake = FakeRelay(RP); fake.start()
_tm.sleep(3.5)
if len(sys.argv) >= 5:
    r = rtsp_describe('/cam')
    check('Ретранслятор знову відповідає: /cam → 302', r.startswith('RTSP/1.0 302') and LOC in r, r.split('\r\n')[0])
# Ім'я замість IP (розв'язується через DNS / hosts)
api_cfg('{"relay_host":"localhost:%d"}' % RP)
_tm.sleep(0.5)
if len(sys.argv) >= 5:
    _tm.sleep(3)
    r = rtsp_describe('/cam')
    check('Ретранслятор: адреса-ім\'я з портом (localhost:%d) — 302 з цим ім\'ям' % RP, r.startswith('RTSP/1.0 302') and ('Location: rtsp://localhost:%d/cam-127.0.0.1\r\n' % RP) in r, ' '.join(l for l in r.split('\r\n') if l.startswith('Location')) or r.split('\r\n')[0])
check('Ретранслятор: адреса-ім\'я — у ONVIF лишається адреса камери', (stream_uri(profs[0]) or '').endswith('/cam') and 'localhost' not in (stream_uri(profs[0]) or ''), str(stream_uri(profs[0])))
code, x = set_vec('H264', 1920, 1080, 15)
code2, x2 = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e, w, hh, fr = x2.find('.//tt:Encoding', NS), x2.find('.//tt:Width', NS), x2.find('.//tt:Height', NS), x2.find('.//tt:FrameRateLimit', NS)
cj = api_get()
check('Ретранслятор: запит регістратора H264 1920×1080 15 кадр/с → камера лишається MJPEG, роздільність і кадр/с застосовано',
      code == 200 and cj.get('codec') == 0 and cj.get('fsize') == 7 and cj.get('fps') == 15 and e.text == 'H264' and w.text == '1920' and hh.text == '1080' and fr.text == '15',
      'codec %s, fsize %s, fps %s; ONVIF %s %sx%s' % (cj.get('codec'), cj.get('fsize'), cj.get('fps'), e.text, w.text, hh.text))
api_cfg('{"relay_clients":"1.2.3.4; rm -rf"}')
check('Ретранслятор: неприпустимий список регістраторів очищається', api_get().get('relay_clients') == '', repr(api_get().get('relay_clients')))
api_cfg('{"relay_clients":"127.0.0.1","relay_host":"a b<x>"}')
check('Ретранслятор: неприпустима адреса очищається (не потрапляє в XML)', api_get().get('relay_host') == '' and stream_uri(profs[0]).endswith('/stream1'), str(stream_uri(profs[0])))
api_cfg('{"relay_on":false,"relay_host":"127.0.0.1:%d"}' % RP)
if len(sys.argv) >= 5:
    r = rtsp_describe('/cam')
    check('Ретранслятор вимкнено: /cam не перенаправляється', not r.startswith('RTSP/1.0 302'), r.split('\r\n')[0])
    api_cfg('{"rtsp_auth":true}')
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
check('Ретранслятор вимкнено: ONVIF знову JPEG, потік камери /stream1, relay = -2', e is not None and e.text == 'JPEG' and stream_uri(profs[0]).endswith('/stream1') and api_status().get('relay') == -2, '%s %s %s' % (e.text if e is not None else '?', stream_uri(profs[0]), api_status().get('relay')))
fake.stop()
set_vec('JPEG', 800, 600, 10)
# Хто може змінювати налаштування (onvif_ctl): чужий регістратор отримує «гаразд», але камера не змінюється
api_cfg('{"onvif_ctl":"192.168.1.50","quality":12}')
code, x = call(M, '<trt:SetVideoEncoderConfiguration><trt:Configuration token="VEC_1"><tt:Name>v</tt:Name><tt:UseCount>1</tt:UseCount>'
                  '<tt:Encoding>JPEG</tt:Encoding><tt:Resolution><tt:Width>800</tt:Width><tt:Height>600</tt:Height></tt:Resolution>'
                  '<tt:Quality>20</tt:Quality><tt:RateControl><tt:FrameRateLimit>5</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval>'
                  '<tt:BitrateLimit>2000</tt:BitrateLimit></tt:RateControl><tt:SessionTimeout>PT60S</tt:SessionTimeout></trt:Configuration>'
                  '<trt:ForcePersistence>true</trt:ForcePersistence></trt:SetVideoEncoderConfiguration>')
cj = api_get()
check('Керування: регістратор не зі списку — відповідь 200, але якість і кадр/с камери не змінились', code == 200 and cj.get('quality') == 12 and cj.get('fps') == 10, 'код %s, якість %s, кадр/с %s' % (code, cj.get('quality'), cj.get('fps')))
up1 = api_status().get('uptime', 0)
code, x = call(D, '<tds:SystemReboot/>')
_tm.sleep(3)
st = api_status()
check('Керування: регістратор не зі списку не перезавантажує камеру', code == 200 and st.get('uptime', 0) >= up1 + 2, 'uptime %s → %s' % (up1, st.get('uptime')))
# 20.12.2026: Hikvision не зі списку переставив годинник камери (налаштування не змінились, а час — так)
TIME_REQ = ('<tds:SetSystemDateAndTime><tds:DateTimeType>Manual</tds:DateTimeType><tds:DaylightSavings>false</tds:DaylightSavings><tds:UTCDateTime>'
            '<tt:Time><tt:Hour>1</tt:Hour><tt:Minute>2</tt:Minute><tt:Second>%d</tt:Second></tt:Time>'
            '<tt:Date><tt:Year>2031</tt:Year><tt:Month>3</tt:Month><tt:Day>4</tt:Day></tt:Date></tds:UTCDateTime></tds:SetSystemDateAndTime>')
code, x = call(D, TIME_REQ % 11)
check('Керування: регістратор не зі списку не переставляє годинник камери', code == 200 and 'встановити час 1930352531' not in api_log(), 'код %s' % code)
api_cfg('{"onvif_ctl":"192.168.1.50, 127.0.0.1"}')
code, x = call(M, '<trt:SetVideoEncoderConfiguration><trt:Configuration token="VEC_1"><tt:Name>v</tt:Name><tt:UseCount>1</tt:UseCount>'
                  '<tt:Encoding>JPEG</tt:Encoding><tt:Resolution><tt:Width>800</tt:Width><tt:Height>600</tt:Height></tt:Resolution>'
                  '<tt:Quality>20</tt:Quality><tt:RateControl><tt:FrameRateLimit>5</tt:FrameRateLimit><tt:EncodingInterval>1</tt:EncodingInterval>'
                  '<tt:BitrateLimit>2000</tt:BitrateLimit></tt:RateControl><tt:SessionTimeout>PT60S</tt:SessionTimeout></trt:Configuration>'
                  '<trt:ForcePersistence>true</trt:ForcePersistence></trt:SetVideoEncoderConfiguration>')
cj = api_get()
check('Керування: регістратор зі списку змінює кадр/с', code == 200 and cj.get('fps') == 5, 'код %s, кадр/с %s, якість %s' % (code, cj.get('fps'), cj.get('quality')))
code, x = call(D, TIME_REQ % 12)
check('Керування: регістратор зі списку встановлює час', code == 200 and 'встановити час 1930352532' in api_log(), 'код %s' % code)
api_cfg('{"onvif_ctl":"","fps":10,"quality":12}')
# Регістратори без MJPEG (h264_alias, Hikvision): поки ретранслятор живий — H.264 і ПРЯМА адреса ретранслятора; не відповідає — JPEG
fake = FakeRelay(RP); fake.start()
api_cfg('{"relay_on":true,"relay_host":"127.0.0.1:%d","relay_clients":"","h264_alias":"127.0.0.1"}' % RP)
_tm.sleep(2.5)
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
su = stream_uri(profs[0]) or ''
check('Без MJPEG: ретранслятор живий — ONVIF H264 і адреса самого ретранслятора', e is not None and e.text == 'H264' and su == 'rtsp://127.0.0.1:%d/cam-127.0.0.1' % RP and api_status().get('relay') == 1,
      '%s %s relay %s' % (e.text if e is not None else '?', su, api_status().get('relay')))
fake.stop()
_tm.sleep(11)
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
su = stream_uri(profs[0]) or ''
check('Без MJPEG: ретранслятор не відповідає — правда (JPEG, /stream1)', e is not None and e.text == 'JPEG' and su.endswith('/stream1'), '%s %s' % (e.text if e is not None else '?', su))
fake = FakeRelay(RP); fake.start()
_tm.sleep(11)
su = stream_uri(profs[0]) or ''
check('Без MJPEG: ретранслятор знову живий — знову його адреса', su == 'rtsp://127.0.0.1:%d/cam-127.0.0.1' % RP, su)
api_cfg('{"h264_alias":"192.168.1.60"}')
code, x = call(M, '<trt:GetVideoEncoderConfiguration><trt:ConfigurationToken>VEC_1</trt:ConfigurationToken></trt:GetVideoEncoderConfiguration>')
e = x.find('.//tt:Encoding', NS)
check('Без MJPEG: регістратор не зі списку — правда (JPEG, /stream1)', e is not None and e.text == 'JPEG' and (stream_uri(profs[0]) or '').endswith('/stream1'), e.text if e is not None else '?')
api_cfg('{"relay_on":false,"h264_alias":""}')
fake.stop()
# CreateProfile: так робить Synology Surveillance Station (збирає власний профіль із відео й звуку)
code, x = call(M, '<trt:CreateProfile><trt:Name>SS_test</trt:Name></trt:CreateProfile>')
pe = x.find('.//trt:Profile', NS)
tok = pe.get('token') if code == 200 and pe is not None else None
check('CreateProfile', tok is not None and pe.get('fixed') == 'false', str(tok))
if tok:
    for act, cfg in (('AddVideoSourceConfiguration', 'VSC_1'), ('AddVideoEncoderConfiguration', 'VEC_2'),
                     ('AddAudioSourceConfiguration', 'ASC_1'), ('AddAudioEncoderConfiguration', 'AEC_1')):
        code, x = call(M, '<trt:%s><trt:ProfileToken>%s</trt:ProfileToken><trt:ConfigurationToken>%s</trt:ConfigurationToken></trt:%s>' % (act, tok, cfg, act))
        check(act, code == 200, 'HTTP %d' % code)
    code, x = call(M, '<trt:GetProfiles/>')
    profs = x.findall('.//trt:Profiles', NS)
    mine = [e for e in profs if e.get('token') == tok]
    check('GetProfiles показує створений профіль (+ 2 фіксовані)', len(profs) == 3 and len(mine) == 1, str([e.get('token') for e in profs]))
    check('  у ньому є звукові налаштування (AudioSource/AudioEncoder)', bool(mine) and mine[0].find('tt:AudioEncoderConfiguration', NS) is not None
          and mine[0].find('tt:AudioSourceConfiguration', NS) is not None)
    code, x = call(M, '<trt:GetStreamUri><trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup><trt:ProfileToken>%s</trt:ProfileToken></trt:GetStreamUri>' % tok)
    u = x.find('.//tt:Uri', NS)
    check('GetStreamUri для створеного профілю (VEC_2 → stream2)', code == 200 and u is not None and u.text.endswith('/stream2'), u.text if u is not None else '')
    code, x = call(M, '<trt:GetProfile><trt:ProfileToken>%s</trt:ProfileToken></trt:GetProfile>' % tok)
    check('GetProfile створеного', code == 200 and x.find('.//trt:Profile', NS) is not None)
    code, x = call(M, '<trt:DeleteProfile><trt:ProfileToken>Profile_1</trt:ProfileToken></trt:DeleteProfile>')
    check('DeleteProfile фіксованого → відмова', code == 400)
    code, x = call(M, '<trt:DeleteProfile><trt:ProfileToken>%s</trt:ProfileToken></trt:DeleteProfile>' % tok)
    check('DeleteProfile створеного', code == 200)
    code, x = call(M, '<trt:GetProfile><trt:ProfileToken>%s</trt:ProfileToken></trt:GetProfile>' % tok)
    check('  після видалення профілю немає', code == 400)
# ---- Події (Events): GetEventProperties, PullPoint, MotionAlarm / CellMotionDetector ----
NS['tev'] = 'http://www.onvif.org/ver10/events/wsdl'
NS['wsnt'] = 'http://docs.oasis-open.org/wsn/b-2'
NS['wsa'] = 'http://www.w3.org/2005/08/addressing'
E = '/onvif/events_service'
EV = ' xmlns:tev="http://www.onvif.org/ver10/events/wsdl" xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2"'
code, x = call(D, '<tds:GetCapabilities><tds:Category>Events</tds:Category></tds:GetCapabilities>', auth=False)
check('GetCapabilities(Events): PullPoint', code == 200 and x.find('.//tt:WSPullPointSupport', NS) is not None
      and x.find('.//tt:WSPullPointSupport', NS).text == 'true')
code, x = call(E, '<tev:GetEventProperties' + EV + '/>')
topics = ET.tostring(x, encoding='unicode')
check('GetEventProperties: теми MotionAlarm і CellMotionDetector/Motion', code == 200 and 'MotionAlarm' in topics and 'CellMotionDetector' in topics)
code, x = call(E, '<tev:GetServiceCapabilities' + EV + '/>')
check('GetServiceCapabilities(Events)', code == 200 and 'WSPullPointSupport' in ET.tostring(x, encoding='unicode'))
# WS-BaseNotification Subscribe (Hikvision): приймається, адреса підписки працює для Renew/Unsubscribe
WSA = ' xmlns:wsa="http://www.w3.org/2005/08/addressing"'
code, x = call(E, '<wsnt:Subscribe' + EV + WSA + '><wsnt:ConsumerReference><wsa:Address>http://192.0.2.1:8000/onvif/notify</wsa:Address>'
                  '</wsnt:ConsumerReference><wsnt:InitialTerminationTime>PT10M</wsnt:InitialTerminationTime></wsnt:Subscribe>')
saddr = x.find('.//wsa:Address', NS)
check('Subscribe (Hikvision): SubscribeResponse з адресою підписки', code == 200 and saddr is not None and '/onvif/subscription_' in saddr.text,
      saddr.text if saddr is not None else ET.tostring(x, encoding='unicode')[:200])
if saddr is not None:
    ssp = '/' + saddr.text.split('/', 3)[3]
    code, x = call(ssp, '<wsnt:Renew' + EV + '><wsnt:TerminationTime>PT10M</wsnt:TerminationTime></wsnt:Renew>')
    check('Subscribe: Renew на адресі підписки', code == 200 and x.find('.//wsnt:TerminationTime', NS) is not None)
    code, x = call(ssp, '<wsnt:Unsubscribe' + EV + '/>')
    check('Subscribe: Unsubscribe', code == 200)
code, x = call(E, '<wsnt:Subscribe' + EV + WSA + '><wsnt:ConsumerReference><wsa:Address>http://192.0.2.1/</wsa:Address></wsnt:ConsumerReference></wsnt:Subscribe>', auth=False)
check('Subscribe без пароля → відмова', code in (400, 401))
code, x = call(E, '<tev:CreatePullPointSubscription' + EV + '><tev:InitialTerminationTime>PT60S</tev:InitialTerminationTime></tev:CreatePullPointSubscription>', auth=False)
check('CreatePullPointSubscription без пароля → відмова', code in (400, 401))
code, x = call(E, '<tev:CreatePullPointSubscription' + EV + '><tev:InitialTerminationTime>PT60S</tev:InitialTerminationTime></tev:CreatePullPointSubscription>')
addr = x.find('.//wsa:Address', NS)
check('CreatePullPointSubscription', code == 200 and addr is not None and '/onvif/subscription_' in addr.text, addr.text if addr is not None else '')
if addr is not None:
    sp = '/' + addr.text.split('/', 3)[3]
    code, x = call(sp, '<tev:PullMessages' + EV + '><tev:Timeout>PT1S</tev:Timeout><tev:MessageLimit>10</tev:MessageLimit></tev:PullMessages>')
    msgs = x.findall('.//wsnt:NotificationMessage', NS)
    ops = [m.find('.//tt:Message', NS).get('PropertyOperation') for m in msgs]
    check('PullMessages: початковий стан (Initialized ×2)', code == 200 and ops == ['Initialized', 'Initialized'], str(ops))
    code, x = call(sp, '<tev:PullMessages' + EV + '><tev:Timeout>PT1S</tev:Timeout><tev:MessageLimit>10</tev:MessageLimit></tev:PullMessages>')
    check('PullMessages без подій → порожньо', code == 200 and not x.findall('.//wsnt:NotificationMessage', NS))
    import json as _json, time as _t
    ck = os.environ.get('IPCAM_COOKIE', '')
    if ck:
        def diag(v):
            rq = urllib.request.Request(BASE + '/api/diag/motion/%d' % v, b'', {'Cookie': ck, 'X-Requested-With': 'ipcam'}, method='POST')
            return urllib.request.urlopen(rq, timeout=5).status
        diag(1)
        code, x = call(sp, '<tev:PullMessages' + EV + '><tev:Timeout>PT3S</tev:Timeout><tev:MessageLimit>10</tev:MessageLimit></tev:PullMessages>')
        vals = [(m.find('.//wsnt:Topic', NS).text, m.find('.//tt:Data/tt:SimpleItem', NS).get('Value')) for m in x.findall('.//wsnt:NotificationMessage', NS)]
        check('Подія «рух почався» доходить (обидві теми, true)', code == 200 and len(vals) == 2 and all(v[1] == 'true' for v in vals), str(vals))
        diag(0)
        code, x = call(sp, '<tev:PullMessages' + EV + '><tev:Timeout>PT3S</tev:Timeout><tev:MessageLimit>10</tev:MessageLimit></tev:PullMessages>')
        vals = [(m.find('.//wsnt:Topic', NS).text, m.find('.//tt:Data/tt:SimpleItem', NS).get('Value')) for m in x.findall('.//wsnt:NotificationMessage', NS)]
        check('Подія «рух закінчився» доходить (false)', code == 200 and len(vals) == 2 and all(v[1] == 'false' for v in vals), str(vals))
    code, x = call(sp, '<wsnt:Renew' + EV + '><wsnt:TerminationTime>PT60S</wsnt:TerminationTime></wsnt:Renew>')
    check('Renew', code == 200 and x.find('.//wsnt:TerminationTime', NS) is not None)
    code, x = call(sp, '<wsnt:Unsubscribe' + EV + '/>')
    check('Unsubscribe', code == 200)
    code, x = call(sp, '<tev:PullMessages' + EV + '><tev:Timeout>PT1S</tev:Timeout><tev:MessageLimit>1</tev:MessageLimit></tev:PullMessages>')
    check('PullMessages після відписки → помилка', code == 400 and x.find('.//s:Fault', NS) is not None)
code, x = call(D, '<tds:GetNotARealAction/>')
check('Невідома дія → помилка SOAP', code in (400, 500) and x.find('.//s:Fault', NS) is not None, 'HTTP %d' % code)
print('Разом: %d успішно, %d помилок' % (ok_count, fail_count))
sys.exit(1 if fail_count else 0)
