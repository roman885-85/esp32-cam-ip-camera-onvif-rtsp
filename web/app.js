'use strict';
// Веб-меню IP-камери ESP32-CAM. Зміни зображення/звуку діють одразу; у пам'ять пристрою — лише кнопкою «Зберегти».
const $ = s => document.querySelector(s), $$ = s => [...document.querySelectorAll(s)];
let ST = null, CFG = null, pending = {}, pendT = 0, netPending = {}, tab = 'live', pollT = 0;

function toast(msg, bad) {
  const t = $('#toast'); t.textContent = msg; t.className = 'toast on' + (bad ? ' bad' : '');
  clearTimeout(toast.t); toast.t = setTimeout(() => t.className = 'toast', bad ? 5000 : 2500);
}

async function api(path, opt = {}) {
  opt.headers = Object.assign({ 'X-Requested-With': 'ipcam' }, opt.headers || {});
  if (opt.json !== undefined) {
    opt.method = opt.method || 'POST'; opt.body = JSON.stringify(opt.json);
    opt.headers['Content-Type'] = 'application/json';
  }
  const ac = new AbortController(), to = setTimeout(() => ac.abort(), opt.timeout || 12000);
  delete opt.timeout; opt.signal = ac.signal;
  let r, j = null;
  try {
    r = await fetch(path, opt);
    if ((r.headers.get('content-type') || '').includes('json')) j = await r.json().catch(() => null);
  } catch (e) {
    throw new Error(e.name === 'AbortError' ? 'камера не відповіла вчасно (слабкий Wi-Fi?)' : e.message);
  } finally { clearTimeout(to); }
  if (r.status === 401) {
    if (j && j.error === 'setup') showSetup(); else showLogin();
    throw new Error('auth');
  }
  if (!r.ok) throw new Error((j && j.error) || ('HTTP ' + r.status));
  return j;
}
const post = (p, j) => api(p, { json: j || {} });
const fail = e => { if (e.message !== 'auth') toast(e.message, true); };

// ---------------------------------------------------------------- опис полів
const WB = ['Авто', 'Сонячно', 'Хмарно', 'Офіс', 'Дім'];
const FX = ['Без ефекту', 'Негатив', 'Чорно-біле', 'Червоний', 'Зелений', 'Синій', 'Сепія'];
const pinOpts = () => [2, 4, 12, 13, 14, 15].map(p => [p, 'GPIO' + p + (p === 4 ? ' (ліхтарик)' : p === 12 ? ' (не тягнути вгору при старті)' : p === 2 ? ' (стартовий)' : '')]);
const TZ = [['EET-2EEST,M3.5.0/3,M10.5.0/4', 'Київ, EET/EEST'], ['UTC0', 'UTC'], ['CET-1CEST,M3.5.0,M10.5.0/3', 'Варшава, Берлін, CET'],
  ['GMT0BST,M3.5.0/1,M10.5.0', 'Лондон'], ['EST5EDT,M3.2.0,M11.1.0', 'Нью-Йорк'], ['<+03>-3', 'UTC+3 без переходу']];
const capR = n => () => ST.caps[n];
const G = {
  video: [
    { k: 'codec', l: 'Кодек відео', t: 'sel', o: [[0, 'MJPEG — основний (типово)'], [1, 'H.264 — додатковий режим']],
      h: 'Основний — MJPEG: до 2048×1536, найбільше кадр/с, без затримки на кодування. H.264 — лише за потреби малого потоку: кадр стискає сам процесор ESP32, тож на цій платі від 96×96 до 800×600: ~17–20 кадр/с на найменших (заміряно: 160×120 — 17, 240×176 — 11, 320×240 — ~5, 640×480 — ~1, 800×600 — менше 1; XGA і більше не вміщаються в пам’ять). Більше дає лише плата з апаратним кодером (ESP32-P4). Повернути MJPEG — тут же, будь-коли; регістратор перепід’єднається сам.' },
    { k: 'fsize', l: 'Роздільність', t: 'sel', o: () => fsSorted().map(i => [i, fsLabel(i, false)]),
      h: 'До XGA (1024×768) сенсор об’єднує сусідні пікселі — в темряві вдвічі менше шуму (заміряно). HD і більше — повний розмір: більше деталей, але й більше шуму; за слабкого світла беріть XGA або додайте освітлення.' },
    { k: 'quality', l: 'Стиснення JPEG', t: 'rng', min: 4, max: 63, h: '4 — найвища якість і найбільший потік; 8–12 — рекомендовано', show: c => c.codec != 1 },
    { k: 'h264_q', l: 'Якість H.264', t: 'rng', min: 18, max: 40, show: c => c.codec == 1,
      h: '18 — найчистіше й найбільший потік; 26 — типово; 40 — найменший потік, видно квадрати' },
    { k: 'h264_kbps', l: 'Межа потоку H.264', t: 'rng', min: 0, max: 8000, step: 100, u: ' кбіт/с', show: c => c.codec == 1,
      h: 'Коли сцена різко змінюється, кодер сам знижує якість, щоб не перевищити межу. 0 — без межі (лише «Якість»).' },
    { k: 'gop', l: 'Повний кадр кожні', t: 'rng', min: 1, max: 10, u: ' с', show: c => c.codec == 1,
      h: 'Між повними кадрами йдуть лише зміни. Частіше — швидше з’являється картинка в регістраторі й після збою Wi-Fi, рідше — менший потік.' },
    { k: 'tnr', l: 'Усереднення кадрів', t: 'sw', show: c => c.codec == 1,
      h: 'Нерухомі ділянки усереднюються з попереднім кадром: менше «зерна» в темряві й менший потік. Рух не розмазується.' },
    { k: 'yuv2buf', l: 'Два буфери кадру', t: 'sw', show: c => c.codec == 1,
      h: 'Датчик знімає наступний кадр, поки кодер стискає попередній — на малих розмірах (до 320×320 і 400×296) кадр/с майже вдвічі більший. Вимкнути — якщо бракує пам’яті (тоді один буфер).' },
    { k: 'auto_q', l: 'Авто-стиснення під Wi-Fi', t: 'sw', show: c => c.codec != 1,
      h: 'Коли Wi-Fi не встигає віддати кадри (клієнти пропускають ≥10 %), камера сама трохи сильніше стискає JPEG, щоб кадри йшли рівно й без стрибків, а коли канал знову вільний — повертає вашу якість. Вище 40 не йде. Вимкніть, щоб завжди було рівно «Стиснення JPEG» (тоді на слабкому Wi-Fi кадри пропускатимуться).' },
    { k: 'motion_on', l: 'Детекція руху', t: 'sw', show: c => c.codec != 1,
      h: 'Камера порівнює зменшені кадри двічі на секунду й повідомляє регістратор (ONVIF: події руху), коли в кадрі щось рухається. Зміну освітлення всієї сцени не враховує. Працює лише з MJPEG; навантаження — розбір кадру (HD ≈180 мс) двічі на секунду, на кадри/с не впливає. Стан руху видно в «Система → Стан».' },
    { k: 'motion_sens', l: 'Чутливість руху', t: 'rng', min: 1, max: 10, show: c => c.motion_on && c.codec != 1,
      h: '1 — лише великі зміни (людина поруч), 5 — типово, 10 — навіть слабкий рух далеко. Якщо «рух» хибно спрацьовує від шуму в темряві — зменште.' },
    { k: 'motion_hold', l: 'Утримання руху', t: 'rng', min: 3, max: 120, u: ' с', show: c => c.motion_on && c.codec != 1,
      h: 'Скільки секунд після останньої зміни вважати, що рух триває (щоб регістратор не рубав запис на шматки).' },
    { k: 'fps', l: 'Кадр/с, основний потік', t: 'rng', min: 1, max: 30, h: ' ' },
    { k: 'sub_fps', l: 'Кадр/с, додатковий потік', t: 'rng', min: 1, max: 30, show: c => c.codec != 1 },
    { k: 'cam_drive', l: 'Сила сигналів камери', t: 'sel', o: [[0, 'Мінімальна — найменше завад Wi-Fi (типово)'], [1, 'Низька'], [2, 'Середня'], [3, 'Максимальна']],
      h: 'Різкі фронти сигналів сенсора й тактової XCLK глушать радіо Wi-Fi на цій платі: з максимальною силою заміряно 6 600 помилок прийому за секунду і відео ~1 кадр/с у регістратор, з мінімальною — ~110 і 27 кадр/с. Підвищуйте, лише якщо на картинці з’являються смуги чи сміття (довгий шлейф камери).' },
    { k: 'xclk', l: 'Частота XCLK', t: 'sel', o: [[8, '8 МГц'], [10, '10 МГц'], [16, '16 МГц'], [20, '20 МГц (типово)'], [24, '24 МГц']], h: 'Вища — більше кадрів, але можливі смуги й завади',
      show: () => !/OV3660|OV5640/.test(ST.sensor) },
  ],
  image: [
    // кольоровість: те саме поле, що «нічний режим» (cfg.night) — 0 кольорове, 2 чорно-біле, 1 авто за освітленістю
    { k: 'night', l: 'Кольоровість', t: 'sel', o: [[0, 'Кольорове — завжди'], [2, 'Чорно-біле — завжди'], [1, 'Авто — у темряві чорно-біле']], h: ' ' },
    { k: 'brightness', l: 'Яскравість', t: 'rng', r: capR('bri') },
    { k: 'contrast', l: 'Контраст', t: 'rng', r: capR('con') },
    { k: 'saturation', l: 'Насиченість', t: 'rng', r: capR('sat') },
    { k: 'sharpness', l: 'Різкість', t: 'rng', r: capR('shp'), show: () => ST.caps.shp[1] > ST.caps.shp[0] },
    { k: 'denoise', l: 'Шумозаглушення', t: 'rng', r: () => [0, ST.caps.dn], show: () => ST.caps.dn > 0, h: '0 — авто (сильніше при слабкому світлі), 1–8 — постійна сила. Більше — менше «зерна», але м’якша картинка' },
    { k: 'special', l: 'Ефект', t: 'sel', o: FX.map((n, i) => [i, n]) },
    { k: 'hmirror', l: 'Дзеркально', t: 'sw' },
    { k: 'vflip', l: 'Перевернути', t: 'sw' },
    { sep: 'Експозиція' },
    { k: 'aec', l: 'Автоекспозиція', t: 'sw' },
    { k: 'ae_level', l: 'Корекція експозиції', t: 'rng', r: capR('ael'), show: c => c.aec },
    { k: 'aec2', l: 'Довга витримка в темряві', t: 'sw', show: c => c.aec, h: 'Сенсор подовжує витримку до трьох кадрів: у темряві яскравіше, але кадр/с падає (HD: 17 → 6) і рух розмазується. Шум не зменшує.' },
    { k: 'aec_value', l: 'Витримка', t: 'rng', r: () => [0, ST.caps.aec], show: c => !c.aec },
    { k: 'agc', l: 'Автопідсилення', t: 'sw' },
    { k: 'gainceiling', l: 'Межа підсилення', t: 'rng', r: () => [0, ST.caps.gc], show: c => c.agc, h: 'Менше — менше шуму вночі, але темніше' },
    { k: 'agc_gain', l: 'Підсилення', t: 'rng', r: () => [0, ST.caps.agc], show: c => !c.agc },
    { sep: 'Баланс білого' },
    { k: 'awb', l: 'Автобаланс білого', t: 'sw' },
    { k: 'awb_gain', l: 'Підсилення балансу', t: 'sw', h: 'Діє разом з готовим «Освітленням» нижче; вимкнено — готове освітлення ігнорується' },
    { k: 'wb_mode', l: 'Освітлення', t: 'sel', o: WB.map((n, i) => [i, n]) },
    { sep: 'Корекція сенсора' },
    { k: 'lenc', l: 'Корекція об’єктива', t: 'sw' },
    { k: 'raw_gma', l: 'Гамма-корекція', t: 'sw' },
    { k: 'bpc', l: 'Биті пікселі (темні)', t: 'sw' },
    { k: 'wpc', l: 'Биті пікселі (світлі)', t: 'sw' },
    { k: 'dcw', l: 'Зменшення (DCW)', t: 'sw' },
  ],
  led: [
    { k: 'led_type', l: 'Що підключено до IO4', t: 'sel', o: [[0, 'Білий світлодіод плати (ліхтарик)'], [1, 'ІЧ-підсвітка (через MOSFET)']], h: 'ІЧ-підсвітка: схема нижче; потрібен об’єктив без ІЧ-фільтра (NoIR)' },
    { k: 'led_mode', l: 'Підсвітка', t: 'sel', o: [[2, 'Авто — вмикається в темряві'], [1, 'Увімкнено'], [0, 'Вимкнено']] },
    { k: 'led_level', l: 'Яскравість', t: 'rng', min: 1, max: 100, u: ' %', h: 'Білий світлодіод яскравий і гріється: для кімнати досить 20–40 %. ІЧ-підсвітка — зазвичай 100 %' },
    { k: 'led_thr', l: 'Поріг темряви', t: 'rng', min: 0, max: 100, show: c => c.led_mode === 2 || c.night === 1, h: 'Темно, коли освітленість на шкалі ≤ порогу. Підсвітка гасне, коли й без неї стане більше за поріг + 8; колір повертається, коли більше за поріг + 3 протягом 5 с. Поріг спільний для підсвітки й «Кольоровість: авто» (у «Зображення»)' },
    { k: 'led_delay', l: 'Затримка', t: 'rng', min: 1, max: 60, u: ' с', show: c => c.led_mode === 2 || c.night === 1, h: 'Скільки секунд має бути темно, перш ніж увімкнути підсвітку й чорно-біле, — щоб не реагувати на тінь' },
  ],
  audio: [
    { k: 'audio_on', l: 'Звук', t: 'sw' },
    { k: 'acodec', l: 'Кодек RTSP / ONVIF', t: 'sel', o: () => ST.acodecs.map((n, i) => [i, n]), h: 'Після зміни регістратор перепід’єднається' },
    { k: 'agc_audio', l: 'Автопідсилення', t: 'sw' },
    { k: 'again', l: 'Підсилення', t: 'rng', min: 0, max: 48, u: ' дБ', h: 'З автопідсиленням — початкове значення' },
    { k: 'hpf', l: 'Зріз гулу (нижче 100 Гц)', t: 'sw' },
  ],
  mic: [
    { k: 'mic_shift', l: 'Тип мікрофона', t: 'sel', o: [[8, 'INMP441 / ICS-43434 / MSM261'], [14, 'SPH0645']] },
    { k: 'mic_ch', l: 'Канал', t: 'sel', o: [[0, 'Лівий (L/R → GND)'], [1, 'Правий (L/R → 3,3 В)']] },
    { k: 'pin_sck', l: 'SCK (BCLK)', t: 'sel', o: pinOpts },
    { k: 'pin_ws', l: 'WS (LRCL)', t: 'sel', o: pinOpts },
    { k: 'pin_sd', l: 'SD (DOUT)', t: 'sel', o: pinOpts },
  ],
  wifi: [
    { k: 'wifi_ssid', l: 'Мережа', t: 'ssid' },
    { k: 'wifi_pass', l: 'Пароль', t: 'pw' },
    { k: 'wifi_txp', l: 'Потужність Wi-Fi', t: 'rng', min: 2, max: 20, u: ' дБм', h: '20 — максимум. Якщо швидкість до камери низька, а сигнал хороший (кращий за −65 дБм), спробуйте 11–14: на слабкому живленні плати передавач на повній потужності просаджує напругу.' },
    { k: 'wifi_ht40', l: 'Канал 40 МГц', t: 'sw', h: 'Вимкнено (20 МГц) — надійніше в забитому ефірі. Вмикайте, лише якщо поруч мало мереж.' },
    { k: 'wifi_ampdu', l: 'Агрегація пакетів (AMPDU)', t: 'sw', h: 'Швидше, але на деяких роутерах відео зупиняється по 0,5–1 с (повтори пакетів). Якщо кадри «рвуться» — вимкніть; діє після перезапуску камери.' },
    { k: 'ap_fallback', l: 'Точка доступу, якщо мережі немає', t: 'sw' },
    { k: 'ap_pass', l: 'Пароль точки доступу', t: 'pw', h: 'Щонайменше 8 знаків' },
  ],
  ip: [
    { k: 'dhcp', l: 'Адреса автоматично (DHCP)', t: 'sw' },
    { k: 'ip', l: 'IP-адреса', t: 'txt', show: c => !c.dhcp },
    { k: 'mask', l: 'Маска', t: 'txt', show: c => !c.dhcp },
    { k: 'gw', l: 'Шлюз', t: 'txt', show: c => !c.dhcp },
    { k: 'dns', l: 'DNS', t: 'txt', show: c => !c.dhcp },
    { k: 'hostname', l: 'Ім’я в мережі', t: 'txt', h: 'Камера відкривається як ім’я.local' },
  ],
  svc: [
    { k: 'http_port', l: 'Порт HTTP / ONVIF', t: 'num' },
    { k: 'rtsp_port', l: 'Порт RTSP', t: 'num' },
    { k: 'rtsp_auth', l: 'Пароль для RTSP', t: 'sw' },
    { k: 'rtsp_tr', l: 'Транспорт відео в RTSP', t: 'sel', o: [[0, 'Авто — як просить регістратор'], [1, 'Лише UDP'], [2, 'Лише TCP']],
      h: 'UDP: загублений пакет псує один кадр, а не зупиняє потік (у слабкому Wi-Fi TCP «застрягає» на ~1 с при кожній втраті). «Лише UDP» — камера відмовляє на запит TCP, і регістратор мусить повторити по UDP (якщо регістратор вміє лише TCP — а Synology з «Протоколом TCP» саме такий, — «Лише UDP» ламає підключення: поверніть «Авто»).' },
    { k: 'mic_stream', l: 'Потік зі звуком для Synology (/audio)', t: 'sw', show: c => c.audio_on,
      h: 'Surveillance Station (Synology) не приймає звук, коли відео MJPEG (так сказано в довідці Synology), а власний кодер H.264 на ESP32 дає лише 2–6 кадр/с. Тому поруч з основним потоком є ще один: rtsp://адреса/audio — крихітне H.264-відео (значок мікрофона, 2 кадри/с, кілька КБ/с) і живий звук G.711. У Synology додайте його другою камерою (User Define, RTSP, шлях /audio): вона дасть звук у перегляді й у записі, а HD-відео лишається в основній камері. Процесор такий потік майже не завантажує.' },
    { k: 'onvif_on', l: 'ONVIF', t: 'sw' },
    { k: 'onvif_set', l: 'Регістратор може змінювати відео', t: 'sw', show: c => c.onvif_on,
      h: 'Увімкнено: регістратор (Synology та ін.) може змінювати якість, роздільність, кадр/с і кодек — що він запише, те камера й застосує та збереже (у журналі видно, що саме змінено). Налаштування «Відео» тоді фактично задає регістратор: він повертає свої значення при підключенні. Вимкнено: регістратор лише підтверджує такі запити, але камера нічого не міняє й лишається з вашими налаштуваннями «Відео».' },
    { k: 'onvif_ctl', l: 'Хто з регістраторів може змінювати', t: 'txt', show: c => c.onvif_on && c.onvif_set,
      h: 'IP-адреси регістраторів через кому, напр. 192.168.1.50 (Synology). Лише вони можуть змінювати відео, зображення, звук і перезавантажувати камеру; іншим камера відповідає «гаразд», але нічого не змінює (у журналі видно, що саме просили). Порожньо — будь-який регістратор. Навіщо: 17.12 Hikvision непомітно поставив усій камері стиснення 34 замість 4.' },
    { k: 'onvif_h264', l: 'H.264 для регістратора', t: 'sw', show: c => c.onvif_on && c.onvif_set,
      h: 'Увімкнено: ONVIF пропонує регістратору вибір формату — MJPEG або H.264 — і керування потоком H.264 (межа кбіт/с, якість, інтервал ключових кадрів). Звук у Synology працює лише з H.264 (так сказано в довідці Synology), а власний кодер плати дає до 800×600 і 0,7–10 кадр/с (чим більший кадр, тим менше): для HD/FHD з 17 кадр/с лишайте MJPEG. Вимкнено: регістратор бачить лише MJPEG, формату й межі потоку в ньому немає.' },
    { k: 'wsd_on', l: 'Пошук ONVIF (WS-Discovery)', t: 'sw' },
  ],
  relay: [
    { k: 'relay_on', l: 'Міст увімкнено', t: 'sw',
      h: 'Через міст ідуть лише регістратори, вписані нижче, і лише поки міст віддає потік цієї камери. Решта клієнтів отримує потік напряму.' },
    { k: 'relay_host', l: 'Адреса моста', t: 'txt', show: c => c.relay_on,
      h: 'IP-адреса сервера з мостом, напр. 192.168.1.50. Інший порт RTSP — через двокрапку: 192.168.1.50:8555.' },
    { k: 'relay_clients', l: 'Регістратори за перенаправленням (Synology)', t: 'txt', show: c => c.relay_on,
      h: 'IP-адреси через кому, напр. 192.168.1.50. Регістратор підключено до адреси камери, а камера відсилає його по відео зі звуком на міст. Міст і Synology можуть бути одним пристроєм.' },
    { k: 'h264_alias', l: 'Регістратори без MJPEG за адресою камери (Hikvision)', t: 'txt', show: c => c.relay_on,
      h: 'IP-адреси через кому, напр. 192.168.1.60. Такий регістратор за перенаправленням не йде, тому камера сама пересилає йому потік моста. Кращий спосіб — підключити його прямо до моста (нижче): тоді лишіть це поле порожнім.' },
  ],
  dev: [
    { k: 'devname', l: 'Назва камери', t: 'txt' },
    { k: 'location', l: 'Розташування', t: 'txt' },
    { k: 'admin_user', l: 'Користувач', t: 'txt' },
  ],
  time: [
    { k: 'tz', l: 'Часовий пояс', t: 'tz' },
    { k: 'ntp_on', l: 'Синхронізація NTP', t: 'sw' },
    { k: 'ntp', l: 'Сервер NTP', t: 'txt', show: c => c.ntp_on },
  ],
  mqtt: [
    { k: 'mqtt_on', l: 'MQTT (Home Assistant)', t: 'sw',
      h: 'Камера сама підключається до брокера й публікує: рух (ON/OFF), доступність (online/offline), сигнал Wi-Fi та службові дані. Лише публікація — команд камера не приймає. Для руху потрібна детекція (Камера → Відео → «Детекція руху»).' },
    { k: 'mqtt_host', l: 'Адреса брокера', t: 'txt', show: c => c.mqtt_on, h: 'IP-адреса або ім’я, напр. 192.168.1.20 (Home Assistant з додатком Mosquitto)' },
    { k: 'mqtt_port', l: 'Порт', t: 'num', show: c => c.mqtt_on, h: 'Звичайно 1883 (без шифрування)' },
    { k: 'mqtt_user', l: 'Користувач', t: 'txt', show: c => c.mqtt_on },
    { k: 'mqtt_pass', l: 'Пароль', t: 'pw', show: c => c.mqtt_on },
    { k: 'mqtt_topic', l: 'Префікс тем', t: 'txt', show: c => c.mqtt_on, h: 'Порожньо — ipcam/<ім’я в мережі>. Теми: <префікс>/status, /motion, /rssi, /info' },
    { k: 'mqtt_ha', l: 'Автовиявлення Home Assistant', t: 'sw', show: c => c.mqtt_on,
      h: 'Камера сама створює в Home Assistant датчик руху й датчик сигналу (теми homeassistant/…/config). Вимкніть, якщо налаштовуєте вручну.' },
  ],
};
G.upd = [
  { k: 'upd_mode', l: 'Нові версії', t: 'sel', o: [[1, 'Повідомляти в меню'], [2, 'Встановлювати самій уночі'], [0, 'Не перевіряти']],
    h: 'Раз на добу камера дивиться сторінку випусків проєкту на GitHub; нічого про себе, крім номера версії, не передає. «Уночі» — з 3-ї до 5-ї години; незбережені зміни налаштувань при цьому зникнуть.' },
];
const NET_GROUPS = ['wifi', 'ip', 'svc', 'relay'];
const FIELD = {}; for (const g in G) for (const f of G[g]) if (f.k) { f.g = g; FIELD[f.k] = f; }

// ---------------------------------------------------------------- побудова форм
function el(tag, attrs, ...kids) {
  const e = document.createElement(tag);
  for (const a in attrs || {}) a === 'class' ? e.className = attrs[a] : a.startsWith('on') ? e.addEventListener(a.slice(2), attrs[a]) : e.setAttribute(a, attrs[a]);
  for (const k of kids) if (k != null) e.append(k);
  return e;
}
// векторний значок зі спрайта в index.html
function ic(n) {
  const s = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); s.setAttribute('class', 'ic');
  const u = document.createElementNS('http://www.w3.org/2000/svg', 'use'); u.setAttribute('href', '#i-' + n);
  s.append(u); return s;
}
function label(b, icon, text) { b.replaceChildren(ic(icon), text ? el('span', { class: 't' }, ' ' + text) : ''); }
// рівень сигналу — чотири стовпчики, як на телефоні
function bars(rssi) {
  const n = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : 1, NS = 'http://www.w3.org/2000/svg';
  const s = document.createElementNS(NS, 'svg'); s.setAttribute('class', 'ic bars'); s.setAttribute('viewBox', '0 0 24 24');
  for (let i = 0; i < 4; i++) {
    const r = document.createElementNS(NS, 'rect');
    for (const [k, v] of Object.entries({ x: 2 + i * 5.5, y: 18 - i * 4.5, width: 4, height: 4 + i * 4.5, rx: 1 })) r.setAttribute(k, v);
    r.setAttribute('class', i < n ? 'b on' : 'b'); s.append(r);
  }
  return s;
}
function opts(f) { return typeof f.o === 'function' ? f.o() : f.o; }
function range(f) { return f.r ? f.r() : [f.min, f.max]; }

function buildForms() {
  for (const box of $$('.form[data-group]')) {
    const g = box.dataset.from || box.dataset.group; box.innerHTML = '';
    let list = G[g];
    if (box.dataset.part) {  // одну групу полів можна розкласти на дві панелі: «a» — до першого заголовка, «b» — від нього
      const k = list.findIndex(x => x.sep);
      list = box.dataset.part === 'a' ? list.slice(0, k) : list.slice(k);
    }
    for (const f of list) {
      if (f.sep) { box.append(el('h3', { style: 'grid-column:1/-1;margin:10px 0 0' }, f.sep)); continue; }
      let ctl;
      if (f.t === 'sw') ctl = el('label', { class: 'sw' }, el('input', { type: 'checkbox', 'data-k': f.k }), el('i'));
      else if (f.t === 'rng') {
        const [a, b] = range(f);
        ctl = el('span', { class: 'ctl' }, el('input', { type: 'range', min: a, max: b, step: f.step || 1, 'data-k': f.k }), el('span', { class: 'v' }));
      } else if (f.t === 'sel') {
        const s = el('select', { 'data-k': f.k }); for (const [v, n] of opts(f)) s.append(el('option', { value: v }, n));
        ctl = s;
      } else if (f.t === 'tz') {
        const s = el('select', { 'data-tzsel': 1 }); for (const [v, n] of TZ) s.append(el('option', { value: v }, n));
        s.append(el('option', { value: '*' }, 'Інший (рядок POSIX TZ)…'));
        ctl = el('span', { class: 'ctl' }, s, el('input', { type: 'text', 'data-k': f.k, class: 'hidden', maxlength: 63 }));
      } else if (f.t === 'ssid') {
        ctl = el('span', { class: 'ctl' }, el('input', { type: 'text', 'data-k': f.k, maxlength: 32, autocomplete: 'off' }),
          el('button', { type: 'button', onclick: scanWifi, title: 'Шукати мережі' }, ic('refresh'), ' Пошук'));
      } else if (f.t === 'pw') ctl = el('input', { type: 'password', 'data-k': f.k, maxlength: 64, autocomplete: 'new-password' });
      else if (f.t === 'num') ctl = el('input', { type: 'number', 'data-k': f.k, min: 1, max: 65535 });
      else ctl = el('input', { type: 'text', 'data-k': f.k, maxlength: f.k === 'hostname' ? 31 : 47 });
      const row = el('label', { class: 'fr', 'data-row': f.k }, el('span', null, f.l), ctl.classList.contains('ctl') || ctl.tagName === 'LABEL' ? ctl : el('span', { class: 'ctl' }, ctl));
      box.append(row);
      if (f.h) box.append(el('div', { class: 'hint', 'data-hint': f.k }, f.h));
      // знайдені мережі — видимим списком: <datalist> на телефонах майже не показується (iOS — ніяк)
      if (f.t === 'ssid') box.append(el('div', { id: 'wifiFound', class: 'wfound hidden' }));
    }
  }
  for (const i of $$('[data-k]')) {
    const f = FIELD[i.dataset.k];
    if (i.type === 'range') {
      i.addEventListener('input', () => { showVal(i, f); change(f, +i.value, true); });
    } else i.addEventListener('change', () => change(f, val(i, f)));
  }
  for (const s of $$('[data-tzsel]')) s.addEventListener('change', () => {
    const inp = s.nextElementSibling;
    if (s.value === '*') { inp.classList.remove('hidden'); inp.focus(); }
    else { inp.classList.add('hidden'); inp.value = s.value; change(FIELD.tz, s.value); }
  });
}
function val(i, f) {
  if (i.type === 'checkbox') return f.num ? (i.checked ? 1 : 0) : i.checked;
  if (i.tagName === 'SELECT' || i.type === 'number' || i.type === 'range') return +i.value;
  return i.value.trim();
}
function showVal(i, f) { const v = i.nextElementSibling; if (v) v.textContent = (f.k === 'h264_kbps' && +i.value === 0 ? 'без межі' : i.value + (f.u || '')); }

function fillForms() {
  for (const i of $$('[data-k]')) {
    const k = i.dataset.k, f = FIELD[k], v = CFG[k];
    if (document.activeElement === i && i.type !== 'range') continue;
    if (f.t === 'pw') { i.value = ''; i.placeholder = CFG[k + '_set'] ? '•••••• (задано; порожньо — без змін)' : 'не задано'; continue; }
    if (v === undefined) continue;
    if (i.type === 'checkbox') i.checked = !!v;
    else i.value = v;
    if (i.type === 'range') showVal(i, f);
    if (f.t === 'tz') {
      const s = i.previousElementSibling, known = TZ.some(t => t[0] === v);
      s.value = known ? v : '*'; i.classList.toggle('hidden', known);
    }
  }
  updShow();
}
function updShow() {
  for (const g in G) for (const f of G[g]) if (f.k) {
    const vis = !f.show || f.show(CFG);
    for (const row of $$(`[data-row="${f.k}"]`)) row.style.display = vis ? '' : 'none';
    for (const h of $$(`[data-hint="${f.k}"]`)) h.style.display = vis ? '' : 'none';
  }
  if (typeof liveFitSoon === 'function') liveFitSoon();
}

// Режими сенсора: ST.fsizes[i] = [назва, ш, в, кадр/с×10, дає сенсор, може H.264]. Індекс i стабільний (він у збережених
// налаштуваннях), а в меню режими йдуть за зростанням площі кадру.
const fsOk = i => !!(ST.fsizes[i] && ST.fsizes[i][4]);
const fsH264 = i => !!(ST.fsizes[i] && ST.fsizes[i][5]);
const fsArea = i => ST.fsizes[i][1] * ST.fsizes[i][2];
const fsSorted = () => ST.fsizes.map((f, i) => i).filter(fsOk).sort((a, b) => fsArea(a) - fsArea(b) || a - b);
// як fsize_h264_for() у прошивці: сам режим, якщо потягне кодер, інакше найбільший із меншою площею (або найменший)
const fsH264Max = () => ST.h264.max;  // найбільший режим H.264 (з /api/status)
function fsH264For(i) {
  if (fsH264(i)) return i;
  const ok = ST.fsizes.map((f, j) => j).filter(j => fsOk(j) && fsH264(j)).sort((a, b) => fsArea(a) - fsArea(b) || a - b);
  const lower = ok.filter(j => fsArea(j) <= fsArea(i));
  return lower.length ? lower[lower.length - 1] : ok[0] ?? 0;
}
const fpsTxt = v => v < 10 ? v.toFixed(1).replace('.', ',') : String(Math.round(v));  // 0,7 · 3 · 10
function fsLabel(i, h264) {
  const f = ST.fsizes[i], dim = `${f[1]}×${f[2]}`;
  return (f[0] === dim ? dim : `${f[0]} — ${dim}`) +
    (h264 ? (fsH264(i) ? (f[6] ? ` (~${fpsTxt(f[6] / 10)} кадр/с)` : '') : ' — перемкне на MJPEG') : f[3] ? ` (~${Math.round(f[3] / 10)} кадр/с)` : '');
}
let fsSig = '';  // які режими дозволені: змінюється, коли датчик визначився вже після відкриття сторінки
const fsSigNow = () => ST.fsizes.map(f => f[4]).join('');

// зміна поля: живі групи — одразу на камеру (без запису); мережа — кнопкою
function change(f, v, slider) {
  if (f.t === 'pw' && !v) return;
  const fsName = i => `${ST.fsizes[i][1]}×${ST.fsizes[i][2]}`;
  CFG[f.k] = v;
  if (f.k === 'codec' && v == 1 && !fsH264(CFG.fsize)) {
    // H.264 кодує процесор ESP32 — великі кадри не потягне: роздільність опускаємо разом із кодеком, щоб на екрані було те, що піде в потік;
    // попередню пам'ятаємо — повернеться разом із MJPEG
    localStorage.fsMjpeg = CFG.fsize;
    const to = fsH264For(CFG.fsize);
    toast(`H.264 тут — до ${fsName(fsH264Max())}: роздільність ${fsName(CFG.fsize)} замінено на ${fsName(to)}. Повернетесь на MJPEG — повернеться й вона`);
    CFG.fsize = pending.fsize = to; fillForms();
  } else if (f.k === 'codec' && v == 0 && localStorage.fsMjpeg !== undefined) {
    const fs = +localStorage.fsMjpeg; delete localStorage.fsMjpeg;
    if (fs !== CFG.fsize && fsOk(fs) && fsArea(fs) > fsArea(CFG.fsize)) { CFG.fsize = pending.fsize = fs; fillForms(); toast(`MJPEG: повернуто ${fsName(fs)}`); }
  } else if (f.k === 'fsize' && CFG.codec == 1 && !fsH264(+v)) {
    // більша роздільність є завжди — лише в MJPEG: перемикаємо кодек, а не забороняємо вибір
    CFG.codec = pending.codec = 0; delete localStorage.fsMjpeg; fillForms();
    toast(`${fsName(v)} буває лише в MJPEG — кодек перемкнено на MJPEG (основний)`);
  }
  // те саме поле може стояти у двох місцях (збоку від відео й у «Зображення») — оновлюємо другу копію
  for (const i of $$(`[data-k="${f.k}"]`)) {
    if (i.type === 'password' || i.dataset.tzsel) continue;
    if (i.type === 'checkbox') i.checked = !!v; else if (i.value != v) { i.value = v; if (i.type === 'range') showVal(i, f); }
  }
  updShow(); if (f.k === 'fsize' || f.k === 'fps' || f.k === 'codec') fpsHint();
  if (NET_GROUPS.includes(f.g)) { netPending[f.k] = v; return; }
  pending[f.k] = v;
  clearTimeout(pendT); pendT = setTimeout(flush, slider ? 180 : 0);
}
let flushing = false;
async function flush() {
  if (flushing) { pendT = setTimeout(flush, 100); return; }
  const p = pending; pending = {};
  if (!Object.keys(p).length) return;
  flushing = true;
  try { const r = await post('/api/config', p); if (r.groups) setDirty(true); }
  catch (e) { fail(e); loadCfg(); }
  flushing = false;
}
function setDirty(d) { $('#dirtyBar').classList.toggle('hidden', !d); }

async function loadCfg() { CFG = await api('/api/config'); fillForms(); }

// ---------------------------------------------------------------- стан
const relayTxt = () => !ST || ST.relay === undefined || ST.relay === -2 ? 'не використовується — усі клієнти напряму з камери' :
  ST.relay === 1 ? 'міст віддає потік цієї камери — вписані регістратори отримують H.264 зі звуком' :
  ST.relay === 0 ? (ST.relay_code === 404 ? 'камеру не додано в міст — додайте її на сторінці моста' :
    ST.relay_code === 503 ? 'міст не отримує потік камери — причина на сторінці моста (найчастіше пароль)' :
    'міст не відповідає') + '. Зараз усі отримують потік напряму з камери' : 'перевіряється…';
const fmtUp = s => { const d = s / 86400 | 0, h = s / 3600 % 24 | 0, m = s / 60 % 60 | 0; return (d ? d + ' д ' : '') + h + ' год ' + m + ' хв'; };
const kb = b => (b / 1024).toFixed(0) + ' КБ';
const mbit = k => k >= 1000 ? (k / 1000).toFixed(1) + ' Мбіт/с' : k + ' кбіт/с';

let timeTried = false;
async function poll() {
  clearTimeout(pollT);
  try {
    ST = await api('/api/status');
    if (!ST.authed) { showLogin(); return; }
    // датчик визначився вже після відкриття сторінки (перезапуск плати) — перелік режимів і діапазони змінились: будуємо форми заново
    if (CFG && fsSig && fsSigNow() !== fsSig) { fsSig = fsSigNow(); buildForms(); fillForms(); }
    // камера не змогла взяти час із інтернету (на цій платі сервери часу мовчать) — один раз за відкриття сторінки
    // даємо їй час комп'ютера: підпис у кадрі, журнал і RTSP/ONVIF матимуть правильну дату
    if (ST.synced === false && !timeTried) { timeTried = true; post('/api/time', { utc: Math.round(Date.now() / 1000) }).catch(() => { }); }
    render(); mqttInfo(); renderBridge();
    { const h = $('#updHdr'); h.classList.toggle('hidden', !ST.upd); h.textContent = ST.upd ? 'Нова версія ' + ST.upd : ''; }
  } catch (e) {
    if (e.message !== 'auth') $('#hdrStat').innerHTML = '<span class="dot bad"></span>немає зв’язку з камерою';
    if (e.message === 'auth') return;
  }
  pollT = setTimeout(poll, document.hidden ? 10000 : 2000);
}

function mqttInfo() {
  const h = $('#mqttState'), m = ST && ST.mqtt; if (!h || !m) return;
  const t = !m.on ? 'MQTT вимкнено.' : m.state === 2 ? `Підключено до брокера. Відправлено повідомлень: ${m.sent}.` : m.state === 3 ? 'Помилка: ' + (m.err || 'невідома') + ' (повтор кожні 10 с)' : 'З’єднуюсь із брокером…';
  if (h.textContent !== t) h.textContent = t;
  h.classList.toggle('warn', m.on && m.state === 3);
}
// межа кадрів: скільки камера справді дає на вибраній роздільності (заміряно на платі, MJPEG, стиснення 10)
function fpsHint() {
  const h = $('[data-hint=fps]'), f = ST.fsizes[CFG.fsize]; if (!h || !f) return;
  const h264 = CFG.codec == 1, max = (CFG.codec == 1 ? f[6] : f[3]) / 10;
  // підписи роздільностей; у H.264 ті, що не потягне кодер, — перемикають на MJPEG
  for (const o of $$('[data-k=fsize] option')) {
    const txt = fsLabel(+o.value, h264);
    if (o.textContent !== txt) o.textContent = txt;
  }
  quickHint();
  if (h264) {
    const e = ST.h264, ms = e.on && e.ms > 0 ? e.ms : 0, cap = ms ? Math.min(max || 30, 1000 / ms) : 0;
    let t = `H.264: кадр стискає сам процесор камери, тож частоту обмежує його швидкість.` +
      (ms ? ` Зараз ${ms.toFixed(1).replace('.', ',')} мс на кадр — до ~${fpsTxt(cap)} кадр/с` + (CFG.fps > cap ? `, вибрані ${CFG.fps} не будуть досягнуті` : '') + '.' : ' Швидкість з’явиться тут, щойно піде відео.') +
      '';
    if (e.err) t += ` Кадрів, що не вмістилися в межу: ${e.err}.`;
    if (h.textContent !== t) h.textContent = t;
    h.classList.toggle('warn', ms > 0 && CFG.fps > cap);
    return;
  }
  let t = max ? `Заміряно на цій платі: ${f[1]}×${f[2]} — ~${max.toFixed(1).replace('.', ',')} кадр/с` + (CFG.fps > max ? ` (вибрані ${CFG.fps} не будуть досягнуті)` : '') + ' при стисненні 10. ' : '';
  t += 'Менше число «Стиснення» — чіткіше, але кадр більший і кадр/с менше (Wi-Fi тягне ~12–20 Мбіт/с).';
  if (h.textContent !== t) h.textContent = t;
  h.classList.remove('warn');
}
// ---------------------------------------------------------------- максимум одним натиском
// Найбільша роздільність / найбільше кадр/с, що дає сенсор: доступні завжди, хай що вибрано (H.264, знижена частота…)
function presets() {
  // кадр/с — заміряні на платі; «найбільше кадр/с» — найбільша роздільність, що ще дає майже стільки ж (±1 кадр/с)
  // у «найбільше…» входять лише класичні режими (QVGA…QXGA): дрібні, квадратні й портретні дають 30 кадр/с, але не для цього
  const fs = ST.fsizes, ok = fsSorted().filter(i => i < 9);  // дозволені режими за зростанням площі
  const fpsAt = i => fs[i] && fs[i][3] ? Math.min(30, Math.round(fs[i][3] / 10)) : 30;
  const big = ok[ok.length - 1];
  let best = 0, bi = fsOk(3) ? 3 : big;
  for (const i of ok) best = Math.max(best, fs[i][3] || 0);
  for (const i of ok) if (fs[i][3] && fs[i][3] >= best - 10) bi = i;
  const base = { codec: 0, quality: Math.max(CFG.quality, 10) };
  const byW = (w, d) => { const i = fs.findIndex(f => f[1] === w); return i >= 0 && fsOk(i) ? i : d; };
  const xga = byW(1024, bi), vga = byW(640, ok[0]);
  return {
    res: { ...base, fsize: big, fps: fpsAt(big) }, fps: { ...base, fsize: bi, fps: fpsAt(bi) },
    bal: { codec: 0, quality: Math.max(CFG.quality, 12), fsize: xga, fps: Math.min(20, fpsAt(xga)) },
    eco: { codec: 0, quality: Math.max(CFG.quality, 16), fsize: vga, fps: Math.min(15, fpsAt(vga)) },
  };
}
function quickHint() {
  const h = $('#quickHint'); if (!h || !ST) return;
  const p = presets(), n = q => `${ST.fsizes[q.fsize][1]}×${ST.fsizes[q.fsize][2]}, ${q.fps} кадр/с`;
  const t = `«Найбільша роздільність» — ${n(p.res)}; «Найбільше кадр/с» — ${n(p.fps)} (заміряно на цій платі). Обидві ставлять MJPEG і стиснення не менше 10` +
    ' — діють будь-коли, навіть якщо зараз H.264 чи інше. Щоб лишилось після перезапуску — «Зберегти».';
  if (h.textContent !== t) h.textContent = t;
}
function applyPreset(q) {
  const wasH264 = CFG.codec == 1;
  for (const k in q) { CFG[k] = pending[k] = q[k]; }
  delete localStorage.fsMjpeg;
  fillForms(); fpsHint();
  clearTimeout(pendT); pendT = setTimeout(flush, 0);
  toast(`Встановлено: ${ST.fsizes[q.fsize][1]}×${ST.fsizes[q.fsize][2]}, ${q.fps} кадр/с, MJPEG` + (wasH264 ? ' (H.264 вимкнено)' : '') + ' — «Зберегти», щоб лишилось');
}
$('#maxRes').addEventListener('click', () => applyPreset(presets().res));
$('#maxFps').addEventListener('click', () => applyPreset(presets().fps));
$('#presetBal').addEventListener('click', () => applyPreset(presets().bal));
$('#presetEco').addEventListener('click', () => applyPreset(presets().eco));
// вказівник: що зараз іде в потік — і куди натиснути, щоб змінити
function goCodec() {
  setTab('video');
  const row = $('[data-row="codec"]'); if (!row) return;
  row.firstElementChild.scrollIntoView({ block: 'center', behavior: 'smooth' });
  row.classList.remove('flash'); void row.offsetWidth; row.classList.add('flash');
  setTimeout(() => row.classList.remove('flash'), 2500);
}
$('#codecChip').addEventListener('click', goCodec);
// значок «Ч/Б» у заголовку веде до перемикача «Кольоровість»
$('#nightHdr').addEventListener('click', () => {
  setTab('image');
  const row = $('[data-row="night"]'); if (!row) return;
  row.firstElementChild.scrollIntoView({ block: 'center', behavior: 'smooth' });
  row.classList.remove('flash'); void row.offsetWidth; row.classList.add('flash');
  setTimeout(() => row.classList.remove('flash'), 2500);
});
$('#hdrStat').addEventListener('click', goCodec);

const RES = { t: [], heap: [], ps: [] };
function pushRes() {
  if (!ST || ST.heap == null) return;
  RES.t.push(Date.now()); RES.heap.push(ST.heap / 1024); RES.ps.push((ST.psram || 0) / 1048576);
  while (RES.t.length > 150) { RES.t.shift(); RES.heap.shift(); RES.ps.shift(); }
  const c = $('#resGraph'); if (!c || tab !== 'sys') return;
  const g = c.getContext('2d'), W = c.width, H = c.height;
  g.clearRect(0, 0, W, H);
  const line = (arr, max, col) => {
    g.strokeStyle = col; g.lineWidth = 2; g.beginPath();
    arr.forEach((y, i) => { const px = i * (W / 149), py = H - 6 - Math.min(1, y / max) * (H - 12); i ? g.lineTo(px, py) : g.moveTo(px, py); });
    g.stroke();
  };
  line(RES.heap, 64, '#4aa3ff'); line(RES.ps, 4, '#3ccf7a');
  $('#resLegend').innerHTML = `<span style="color:#4aa3ff">■</span> внутрішня пам’ять: ${RES.heap[RES.heap.length - 1].toFixed(1)} КБ (найменше за запуск ${(ST.heap_min / 1024).toFixed(1)} КБ, шкала 0–64) · ` +
    `<span style="color:#3ccf7a">■</span> PSRAM: ${RES.ps[RES.ps.length - 1].toFixed(2)} МБ (шкала 0–4)` +
    (ST.stack_free ? ` · запас стека потоків: HTTP ${ST.stack_free.http} Б, RTSP ${ST.stack_free.rtsp} Б` : '') +
    (ST.wifi ? `<br>Радіо Wi-Fi: режим ${ST.wifi.phy}, потужність ${(ST.wifi.txp_q / 4).toFixed(1)} дБм, канал ${ST.wifi.ch}` : '') +
    (ST.tcp && ST.tcp.length ? '<br>TCP-з’єднання (вікно перевантаження / вікно одержувача, у сегментах; RTO мс; повторів поспіль; у черзі): ' +
      ST.tcp.map(t => `${t.ip}:${t.port} → ${t.cwnd}/${t.wnd}, RTO ${t.rto}, повторів ${t.rtx}, черга ${t.q}`).join(' · ') : '');
}
function render() {
  const v = ST.video, n = ST.net, a = ST.audio;
  pushRes();
  for (const e of $$('.devname')) e.textContent = ST.name;
  document.title = ST.name + ' — IP-камера';
  const ok = v.fps > 0;
  const cname = v.codec === 1 ? 'H.264' : 'MJPEG';
  // скільки кадрів ДОХОДИТЬ до глядача: у цьому вікні — точний вимір; інакше — частка кадрів, які встигли взяти клієнти (RTSP, веб)
  const fr = x => x.toFixed(1).replace('.', ',');
  let del = null, delSrc = '';
  if (playing && v.codec === 0 && viewFps !== null) { del = viewFps; delSrc = 'у цьому вікні'; }
  else if (v.dsent + v.dskip >= 3 && v.fps > 0) { del = v.fps * v.dsent / (v.dsent + v.dskip); delSrc = 'до клієнтів'; }
  const slow = del !== null && v.fps > 2 && del < v.fps * 0.5;
  $('#hdrStat').innerHTML = `<span class="dot${ok ? '' : ' bad'}"></span>${ok ? `${v.w}×${v.h} · ${cname} · знімає ${fr(v.fps)} кадр/с${del !== null ? ` · доходить ${fr(del)}` : ''} · ${mbit(v.kbps)}${v.q_extra ? ` · Wi-Fi не встигає: стиснення +${v.q_extra}` : ''}${v.q_floor && v.codec === 0 && CFG && v.q_floor > CFG.quality + (v.q_extra || 0) ? ` · якість обмежено каналом датчика: ${v.q_floor}` : ''}` : 'немає кадрів'}` +
    (n.sta ? ` · Wi-Fi ${n.rssi} дБм` : n.ap ? ' · точка доступу' : '');
  const tip = `Відео зараз: ${cname}${v.codec === 1 ? ' (додатковий режим)' : ' (основний)'}. Натисніть — налаштування «Відео»: кодек, роздільність, кадр/с, максимум одним натиском`;
  $('#hdrStat').title = tip;
  const chip = $('#codecChip'), ct = `${cname} · ${v.w}×${v.h}`;
  if (chip.textContent !== ct) chip.textContent = ct;
  chip.title = tip;
  for (const e of $$('.codecNow')) e.textContent = cname + (v.codec === 1 ? ' (додатковий режим)' : ' (основний)');
  setDirty(ST.dirty);
  // H.264 не запустився — камера сама повернулась на MJPEG: показати чому і привести форму до того, що діє
  const hf = $('#h264Fail'), why = ST.h264fail || '';
  hf.classList.toggle('hidden', !why);
  if (why && hf.textContent !== why) { hf.textContent = why; if (render.hf !== why) toast(why, true); }
  render.hf = why;
  if (why && CFG.codec == 1 && pending.codec === undefined) { CFG.codec = 0; fillForms(); }
  fpsHint();
  // кодек змінився (тут, з регістратора чи з іншого вікна) — перегляд перемикається між <video> і знімками
  if (render.codec !== undefined && render.codec !== v.codec) setPlay(playing);
  render.codec = v.codec;
  // просідання живлення: камера перезапускається посеред потоку — регістратор і програми її «гублять»
  const wb = $('#warnBar'), bo = /просідання/.test(ST.reset || '');
  wb.classList.toggle('hidden', !bo);
  if (bo) wb.textContent = `Останній запуск — після просідання живлення (${fmtUp(ST.uptime)} тому). Під час відео плата бере до 0,5 А поштовхами, і слабке живлення її перезапускає — тоді регістратор і програми знаходять камеру, але не можуть під'єднатися. Потрібен блок 5 В ≥ 1 А на виводи 5V/GND коротким товстим дротом (не від USB-перехідника).`;
  // рівень звуку
  const pct = a.on ? Math.max(0, Math.min(100, (a.peak + 60) / 60 * 100)) : 0;
  $('#lvl').style.width = $('#lvl2').style.width = pct + '%';
  $('#lvlTxt').textContent = a.on ? `пік ${a.peak.toFixed(0)} дБ · середнє ${a.rms.toFixed(0)} дБ · підсилення ${a.gain.toFixed(0)} дБ · ${a.rate / 1000} кГц` : 'звук вимкнено';
  // плитки
  const tiles = [
    [ok ? `${v.w}×${v.h}` : '—', 'роздільність'], [fr(v.fps), 'кадр/с — знімає камера'], [del !== null ? fr(del) : '—', del !== null ? `кадр/с — доходить ${delSrc}` : 'кадр/с — доходить (немає глядачів)'], [mbit(v.kbps), 'потік камери'], [kb(v.frame), 'кадр'],
    [n.sta ? n.rssi + ' дБм' : '—', 'сигнал Wi-Fi'], [ST.rtsp.length + ST.mjpeg + (ST.live || 0), 'клієнтів'], [kb(ST.heap), 'вільна пам’ять'], [fmtUp(ST.uptime), 'час роботи']];
  $('#liveStats').innerHTML = tiles.map(t => `<div class="stat"><b>${t[0]}</b><span>${t[1]}</span></div>`).join('');
  const nw = $('#netWarn');
  nw.classList.toggle('hidden', !slow);
  if (slow) nw.textContent = `Wi-Fi не встигає: камера знімає ${fr(v.fps)} кадр/с, а ${delSrc} доходить лише ${fr(del)}. Кадри, які канал не взяв, пропадають. `
    + 'Причини: слабкий сигнал або завади, багато глядачів/регістратор одразу. Зменште роздільність або кадр/с («Економний»), залиште один потік у регістраторі.';
  renderLight();
  if (tab === 'sys') renderSys();
  if (tab === 'conn') renderConn();
}

// ліхтарик: шкала освітленості з порогом, стан і причина (живий огник, поки світить)
function renderLight() {
  const L = ST.light; if (!L) return;
  const b = $('#ledBtn');
  b.classList.toggle('primary', L.on); b.classList.toggle('auto', L.mode === 2);
  const nm = CFG.led_type === 1 ? 'ІЧ-підсвітка' : 'Ліхтарик';
  b.title = nm + ': ' + L.why;
  const lv = L.level >= 0 ? L.level : 0;
  $('#lightBar').style.width = lv + '%';
  $('#lightBar').classList.toggle('dark', L.level >= 0 && L.level <= L.thr);
  $('#lightThr').style.left = L.thr + '%';
  $('#lightThr').style.display = L.mode === 2 || CFG.night === 1 ? '' : 'none';
  $('#lightNow').textContent = L.level >= 0 ? `Освітленість зараз: ${L.level}` + (L.mode === 2 ? ` · поріг ${L.thr}` : '') : 'Освітленість невідома';
  $('#lightDot').className = 'ldot' + (L.on ? ' on' : '');
  $('#lightTxt').textContent = (L.on ? `Світить ${L.duty} % — ` : '') + L.why;
  $('#ledHdr').classList.toggle('hidden', !L.on);
  $('#ledHdr').classList.toggle('ir', CFG.led_type === 1);
  $('#ledHdr').title = nm + ': ' + L.why;
  $('#nightTxt').textContent = 'Кольоровість: ' + (L.night_why || '—');
  $('#nightHdr').classList.toggle('hidden', !L.night);
  $('#nightHdr').title = 'Зараз чорно-біле: ' + (L.night_why || '') + '. Натисніть — перемикач «Кольоровість»';
  // підказка під перемикачем «Кольоровість»: що діє зараз і чому, поріг — тут же числом
  const nh = $('[data-hint=night]');
  if (nh) {
    const t = (L.night ? 'Зараз чорно-біле' : 'Зараз кольорове') + (L.night_why ? ': ' + L.night_why : '') +
      (CFG.night === 1 ? `. Авто: чорно-біле, коли освітленість ≤ ${L.thr} (зараз ${L.level >= 0 ? L.level : '—'}); поріг і затримка — у «Підсвітка».` : '.') +
      (CFG.special === 2 && CFG.night !== 2 ? ' Увага: «Ефект» нижче — «Чорно-біле», тож кольору не буде за будь-якого вибору тут.' : '');
    if (nh.textContent !== t) nh.textContent = t;
    nh.classList.toggle('warn', CFG.special === 2 && CFG.night !== 2);
  }
  const w = $('#irWiring'); if (CFG.led_type === 1 && !w.dataset.opened) { w.open = true; w.dataset.opened = 1; }
}

function renderSys() {
  const n = ST.net, rows = [
    ['Модель', ST.model], ['Прошивка', ST.fw + ' (розділ ' + ST.part + ')'], ['Серійний номер', ST.serial], ['Сенсор', ST.sensor],
    ['MAC', n.mac], ['IP-адреса', n.sta ? `${n.ip} / ${n.mask}, шлюз ${n.gw}, DNS ${n.dns}` : 'не під’єднано'],
    ['Wi-Fi', n.sta ? `«${n.ssid}», канал ${n.ch}, ${n.rssi} дБм` : '—'],
    ['Точка доступу', n.ap ? `«${n.ap_ssid}», ${n.ap_ip}` : 'вимкнено'],
    ['Час роботи', fmtUp(ST.uptime)], ['Причина запуску', ST.reset],
    ['Пам’ять', `${kb(ST.heap)} вільно (мінімум ${kb(ST.heap_min)})`], ['PSRAM', `${kb(ST.psram)} з ${kb(ST.psram_total)}`],
    ['Процесор', ST.cpu + ' МГц'], ['Помилки кадрів', ST.video.errors],
    ['Міст', relayTxt()]];
  const B = ST.board;
  if (B && B.idf) rows.splice(4, 0,
    ['Плата', `${B.chip}, ревізія v${Math.floor(B.rev / 100)}.${B.rev % 100}, ${B.cores} ядра по ${B.cpu} МГц; ESP-IDF ${B.idf}`],
    ['Флеш і PSRAM', `флеш ${B.flash_mb} МБ, ${B.flash_mhz || '?'} МГц; PSRAM ${B.psram_mhz || '?'} МГц, найменше вільної від запуску ${kb(B.psram_min)}`],
    ['Найбільші вільні шматки', `внутрішня пам’ять ${kb(B.heap_block)} (буфери DMA датчика), PSRAM ${kb(B.psram_block)} (кадри)`]);
  $('#sysInfo').innerHTML = rows.map(r => `<tr><td>${r[0]}</td><td>${esc(r[1])}</td></tr>`).join('');
  $('#crashBtn').classList.toggle('hidden', !ST.crash);
  $('#clock').textContent = 'Час камери: ' + new Date(ST.time * 1000).toLocaleString('uk-UA') + (ST.synced ? '' : ' (не синхронізовано)');
}
// ---------------------------------------------------------------- оновлення з GitHub
let UPD = null, updT = 0;
async function updPoll() {
  clearTimeout(updT);
  try { UPD = await api('/api/update'); } catch (e) { if (UPD && UPD.state === 'reboot') return; }
  updRender();
  if (UPD && UPD.state === 'reboot') return waitBack('Нову версію записано, камера перезапускається…');
  if (tab === 'sys' || (UPD && UPD.state !== 'idle')) updT = setTimeout(updPoll, UPD && UPD.state !== 'idle' ? 1000 : 15000);
}
function updRender() {
  const u = UPD; if (!u) return;
  const busy = u.state !== 'idle', t = $('#updTxt'), day = u.date ? ' від ' + u.date.split('-').reverse().join('.') : '';
  t.classList.toggle('warn', !!u.err && !busy);
  t.textContent = u.state === 'check' ? 'Питаю GitHub… Під час показу відео це може тривати до хвилини.'
    : u.state === 'install' ? `Встановлюю ${u.latest}: ${kb(u.done)} з ${kb(u.size)}. Не вимикайте живлення. Відео на цей час зупинено.`
    : u.state === 'reboot' ? 'Записано. Камера перезапускається…'
    : u.err ? `Не вдалося: ${u.err}. Зараз на камері ${u.cur}.`
    : u.newer ? `Є нова версія ${u.latest}${day}. Зараз на камері ${u.cur}.`
    : u.latest ? `На камері ${u.cur}${version(u.cur, u.latest) > 0 ? ` — новіша за випуск ${u.latest}` : ' — остання версія'}. Перевірено ${new Date(u.checked * 1000).toLocaleString('uk-UA', { dateStyle: 'short', timeStyle: 'short' })}.`
    : `На камері ${u.cur}. Нові версії ще не перевірялись.`;
  $('#updNotes').textContent = u.notes; $('#updNotes').classList.toggle('hidden', !u.newer || !u.notes);
  const b = $('#updIns'); b.textContent = 'Оновити до ' + u.latest; b.classList.toggle('hidden', !u.newer); b.disabled = busy; $('#updChk').disabled = busy; $('#otaBtn').disabled = busy;
  $('#updPage').href = u.page; $('#updPage').classList.toggle('hidden', !u.latest);
  const p = $('#otaProg'); if (u.state === 'install') { p.classList.remove('hidden'); p.firstElementChild.style.width = (u.size ? u.done / u.size * 100 : 0) + '%'; } else if (!busy && u.err) p.classList.add('hidden');
}
const version = (a, b) => { const x = a.split('.'), y = b.split('.'); for (let i = 0; i < 4; i++) { const d = (+x[i] || 0) - (+y[i] || 0); if (d) return d; } return 0; };
async function updDo(what) { try { await post('/api/update/' + what); } catch (e) { fail(e); } updPoll(); }

const esc = s => String(s).replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' })[c]);

// Вкладка «Міст»: стан, посилання на сторінку моста з уже вписаною камерою і команди мастра з адресою цієї камери
function renderBridge() {
  const s = $('#relayState'); s.textContent = 'Зараз: ' + relayTxt(); s.classList.toggle('warn', ST.relay === 0);
  if (tab !== 'bridge' || !CFG) return;
  // команди — з тією адресою, за якою меню відкрито зараз: вона точно доступна (зокрема через VPN, порт моста 81xx)
  const ip = ST.net.sta ? ST.net.ip : location.hostname, h = location.origin, far = /^81\d\d$/.test(location.port);
  const host = far ? location.hostname : (CFG.relay_host || '').split(':')[0], a = $('#bridgeOpen');
  a.classList.toggle('hidden', !host);
  a.href = `http://${host}:8090/#add=${ip}&name=${encodeURIComponent(CFG.devname || '')}`;
  for (const e of $$('#tab-bridge .ipv')) e.textContent = ip;
  const cmd = {
    win: `cd $env:TEMP; iwr ${h}/bridge.zip -OutFile bridge.zip -UseBasicParsing; Expand-Archive bridge.zip . -Force; .\\ipcam-bridge\\install-windows.cmd`,
    mac: `cd ~/Downloads && curl -O ${h}/bridge.zip && unzip -oq bridge.zip && sh ipcam-bridge/install-mac.command`,
    lin: `curl -O ${h}/bridge.zip && python3 -m zipfile -e bridge.zip . && sudo sh ipcam-bridge/install.sh`,
  };
  for (const p of $$('#tab-bridge .cmd')) {
    const t = cmd[p.dataset.cmd];
    if (p.dataset.t !== t) { p.dataset.t = t; p.replaceChildren(el('code', {}, t), el('button', { class: 'copy', 'data-copy': t }, 'копіювати')); }
  }
}
function renderConn() {
  const ip = ST.net.sta ? ST.net.ip : location.hostname, hp = CFG.http_port, rp = CFG.rtsp_port;
  const h = 'http://' + ip + (hp === 80 ? '' : ':' + hp), rt = 'rtsp://' + ip + (rp === 554 ? '' : ':' + rp);
  const h264 = ST.video.codec === 1;
  const urls = [['RTSP, потік 1 (основний)' + (h264 ? ', H.264' : ', MJPEG'), rt + '/stream1'], ['RTSP, потік 2 (додатковий)' + (h264 ? ', той самий H.264' : ''), rt + '/stream2'],
    ['ONVIF', h + '/onvif/device_service'], ['Знімок JPEG', h + '/snapshot.jpg'], [h264 ? 'MJPEG (у режимі H.264 — 2 знімки на секунду)' : 'MJPEG', h + '/mjpeg'], ['Звук WAV', h + '/audio.wav']];
  if (CFG.mic_stream && CFG.audio_on) urls.splice(2, 0, ['RTSP, потік зі звуком для Synology (H.264-значок + G.711)', rt + '/audio']);
  // перемальовувати лише коли адреси змінились: інакше оновлення стану (раз на 2 с) збиває виділення тексту мишею
  const uh = urls.map(u => `<tr><td>${u[0]}</td><td><code>${esc(u[1])}</code><button class="copy" data-copy="${esc(u[1])}">копіювати</button></td></tr>`).join('');
  if ($('#urls').dataset.h !== uh) { $('#urls').innerHTML = uh; $('#urls').dataset.h = uh; }
  for (const e of $$('.ipv')) e.textContent = ip;
  for (const e of $$('.httpport')) e.textContent = hp;
  for (const e of $$('.mdns')) e.textContent = (CFG.hostname || '') + '.local';
  const cl = ST.rtsp.map(c => `<tr><td>${esc(c.ip)}</td><td>${esc(c.proto)}, потік ${c.stream}, ${c.playing ? `${c.fps !== undefined ? c.fps.toFixed(1).replace('.', ',') + ' кадр/с, ' : ''}${mbit(c.kbps)}` : 'пауза'}<br><span class="muted">${esc(c.ua || '')}</span></td></tr>`);
  if (ST.mjpeg) cl.push(`<tr><td>MJPEG</td><td>${ST.mjpeg} перегляд(и)</td></tr>`);
  if (ST.live) cl.push(`<tr><td>Браузер</td><td>${ST.live} перегляд(и) H.264</td></tr>`);
  $('#clients').innerHTML = cl.join('') || '<tr><td colspan=2 class="muted">нікого немає</td></tr>';
}
// Копіювання. navigator.clipboard є лише на https:// і localhost — на http://<адреса камери> його немає, тому
// запасний шлях: прихований textarea + execCommand('copy') (працює на http у всіх браузерах).
function copyText(t) {
  const old = () => {
    const a = document.createElement('textarea');
    a.value = t; a.setAttribute('readonly', ''); a.style.cssText = 'position:fixed;top:0;left:0;opacity:0';
    document.body.appendChild(a); a.focus(); a.select(); a.setSelectionRange(0, t.length);
    let ok = false;
    try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
    a.remove();
    return ok;
  };
  if (window.isSecureContext && navigator.clipboard) return navigator.clipboard.writeText(t).then(() => true, () => old());
  return Promise.resolve(old());
}
document.addEventListener('click', e => {
  const c = e.target.dataset && e.target.dataset.copy;
  if (!c) return;
  copyText(c).then(ok => {
    if (ok) { toast('Скопійовано: ' + c); return; }
    // браузер заборонив — виділяємо адресу, щоб скопіювати вручну
    const code = e.target.previousElementSibling, r = document.createRange();
    r.selectNodeContents(code); getSelection().removeAllRanges(); getSelection().addRange(r);
    toast('Браузер не дав скопіювати — адресу виділено, натисніть Ctrl+C (⌘C)');
  });
});

// ---------------------------------------------------------------- перегляд
let playing = false;
// Прихована вкладка (інша вкладка, згорнуте вікно) і далі тягнула б повний HD-потік: 19.12.2026 дві такі вкладки забирали ≈10 Мбіт/с
// Wi-Fi камери, а регістраторам лишалося 5 кадр/с. Тому за 10 с після приховування перегляд спиняється, а з поверненням іде далі.
let bg = false, bgT = 0;
document.addEventListener('visibilitychange', () => {
  clearTimeout(bgT);
  const pause = () => {
    if (!document.hidden) return;
    if (document.pictureInPictureElement) { bgT = setTimeout(pause, 10000); return; }  // «вікно поверх інших» — відео дивляться
    bg = true; setPlay(playing);
  };
  if (document.hidden) bgT = setTimeout(pause, 10000);
  else if (bg) { bg = false; setPlay(playing); }
});
// Пішли зі сторінки: браузер може тримати її «замороженою» для кнопки «Назад» разом із незакритим потоком — 20.12.2026 він 45 с
// займав одне з 5 місць камери, потрібних і регістраторам. Тому потік закриваємо самі, а після повернення відкриваємо знову.
addEventListener('pagehide', () => { clearTimeout(bgT); bg = true; setPlay(playing); });
addEventListener('pageshow', e => { if (e.persisted && bg && !document.hidden) { bg = false; setPlay(playing); } });
function setPlay(on) {
  playing = on;
  showLive($('#liveImg'), $('#liveVid'), !bg && on && tab === 'live', '/mjpeg');
  showLive($('#imgPreview'), $('#imgPreviewVid'), !bg && tab === 'image', '/mjpeg?fps=8');
  showLive($('#vidPreview'), $('#vidPreviewVid'), !bg && tab === 'video', '/mjpeg');
}

// ---------------------------------------------------------------- H.264 у браузері
// Камера шле кадри H.264 як є (/api/live.h264); тут вони загортаються у фрагменти MP4 для <video> (Media Source).
// Без Media Source (старий iPhone) або якщо браузер не бере цей профіль — знімки JPEG (/mjpeg, 2 на секунду).
const MSrc = window.ManagedMediaSource || window.MediaSource;
let h264Off = !MSrc;
const players = {};
const liveCodec = () => ST && ST.video && ST.video.codec !== undefined ? ST.video.codec : CFG ? +CFG.codec : 0;
// Перегляд MJPEG через fetch: <img src> при відмові камери (503), обриві чи зависанні мовчки лишав порожній екран і
// не повторював запит — звідси «відео працює через раз». Тут: повтор із паузою, сторож «5 с без кадру» і сповіщення.
const mjp = {};
// Реальна частота кадрів, що дійшли до цього вікна (а не те, що знімає камера): оновлюється раз на 3 с, null — перегляд не працює
let viewFps = null;
function mjpegStop(img) { const m = mjp[img.id]; if (m) { m.stop(); delete mjp[img.id]; } if (img.id === 'liveImg' || !Object.keys(mjp).length) viewFps = null; }
function mjpegPlay(img, url) {
  mjpegStop(img);
  if (!(window.ReadableStream && window.AbortController && window.Blob && window.URL && URL.createObjectURL)) {
    img.src = url + (url.includes('?') ? '&' : '?') + 't=' + Date.now();
    return;
  }
  let alive = true, ac = null, last = Date.now(), tries = 0, shown = null, warned = false, vn = 0, vt = Date.now();
  const dec = new TextDecoder('latin1');
  const watch = setInterval(() => {
    if (alive && ac && Date.now() - last > 5000) ac.abort();
    const now = Date.now();
    if (now - vt >= 3000) { viewFps = vn * 1000 / (now - vt); vn = 0; vt = now; render.viewAt = now; if (ST) render(); }
  }, 1000);
  const show = jpg => {
    const u = URL.createObjectURL(new Blob([jpg], { type: 'image/jpeg' }));
    vn++;
    const old = shown; shown = u; img.src = u;
    if (old) setTimeout(() => URL.revokeObjectURL(old), 400);
  };
  (async () => {
    while (alive) {
      ac = new AbortController(); last = Date.now();
      try {
        const r = await fetch(url, { headers: { 'X-Requested-With': 'ipcam' }, signal: ac.signal, cache: 'no-store' });
        if (!r.ok) throw new Error('HTTP ' + r.status);
        const rd = r.body.getReader();
        let parts = [], have = 0, need = -1;
        const take = n => {
          const out = new Uint8Array(n); let o = 0;
          while (o < n && parts.length) {
            const p = parts[0], k = Math.min(p.length, n - o);
            out.set(p.subarray(0, k), o); o += k;
            if (k === p.length) parts.shift(); else parts[0] = p.subarray(k);
          }
          have -= o; return out;
        };
        const head = () => { let s = '', n = 0; for (const p of parts) { s += dec.decode(p.subarray(0, Math.min(p.length, 600 - n))); n += p.length; if (n >= 600) break; } return s; };
        for (;;) {
          const { value, done } = await rd.read();
          if (done) break;
          last = Date.now(); parts.push(value); have += value.length;
          for (;;) {
            if (need < 0) {
              const h = head(), i = h.indexOf('\r\n\r\n');
              if (i < 0) { if (have > 600) { parts = []; have = 0; } break; }
              const m = /Content-Length:\s*(\d+)/i.exec(h.slice(0, i));
              take(i + 4);
              if (!m) continue;
              need = +m[1];
            }
            if (have < need + 2) break;
            const jpg = take(need); take(Math.min(2, have)); need = -1;
            tries = 0; warned = false; show(jpg);
          }
        }
      } catch (e) { if (!alive) return; }
      if (!alive) return;
      tries++;
      if (tries === 3 && !warned) { warned = true; toast('Камера не віддає відео — повторюю з’єднання…', true); }
      await new Promise(res => setTimeout(res, Math.min(300 * tries, 2500)));
    }
  })();
  mjp[img.id] = { stop() { alive = false; clearInterval(watch); if (ac) ac.abort(); if (shown) URL.revokeObjectURL(shown); shown = null; } };
}
function showLive(img, vid, on, mjpegUrl) {
  if (players[img.id]) { players[img.id].stop(); delete players[img.id]; }
  const h264 = on && liveCodec() === 1 && !h264Off;
  img.classList.toggle('hidden', h264); vid.classList.toggle('hidden', !h264);
  if (!h264) {
    if (vid.getAttribute('src')) { vid.removeAttribute('src'); vid.load(); }
    if (on) mjpegPlay(img, mjpegUrl);
    else { mjpegStop(img); img.removeAttribute('src'); }
    return;
  }
  mjpegStop(img);
  img.src = '';
  const p = players[img.id] = h264Play(vid, '/api/live.h264', err => {
    if (players[img.id] !== p) return;
    delete players[img.id];
    if (err && err.fatal) { h264Off = true; toast('Браузер не показує H.264 (' + err.message + ') — показую знімки', true); }
    // кодек перемкнули, камера перезапустилася чи мережа обірвалася — під'єднатися знову
    setTimeout(() => { if (bg) return; if (!players[img.id] && img.id === 'liveImg' ? playing && tab === 'live' : tab === (img.id === 'vidPreview' ? 'video' : 'image')) showLive(img, vid, true, mjpegUrl); }, err ? 1500 : 300);
  });
}
const u8 = a => new Uint8Array(a);
const u32 = v => u8([v >>> 24, (v >>> 16) & 255, (v >>> 8) & 255, v & 255]);
const u16 = v => u8([(v >>> 8) & 255, v & 255]);
const str4 = s => u8([...s].map(c => c.charCodeAt(0)));
function cat(...a) { let n = 0; for (const x of a) n += x.length; const o = new Uint8Array(n); let i = 0; for (const x of a) { o.set(x, i); i += x.length; } return o; }
const box = (t, ...p) => { const b = cat(u32(0), str4(t), ...p); b.set(u32(b.length), 0); return b; };
const fbox = (t, ver, fl, ...p) => box(t, u8([ver, fl >>> 16 & 255, fl >>> 8 & 255, fl & 255]), ...p);
const Z = n => new Uint8Array(n);
const MTX = cat(u32(0x10000), Z(12), u32(0x10000), Z(12), u32(0x40000000));
function mp4Init(sps, pps, w, h) {
  const avcC = box('avcC', u8([1, sps[1], sps[2], sps[3], 0xff, 0xe1]), u16(sps.length), sps, u8([1]), u16(pps.length), pps);
  const avc1 = box('avc1', Z(6), u16(1), Z(16), u16(w), u16(h), u32(0x480000), u32(0x480000), u32(0), u16(1), Z(32), u16(0x18), u16(0xffff), avcC);
  const stbl = box('stbl', fbox('stsd', 0, 0, u32(1), avc1), fbox('stts', 0, 0, u32(0)), fbox('stsc', 0, 0, u32(0)),
    fbox('stsz', 0, 0, u32(0), u32(0)), fbox('stco', 0, 0, u32(0)));
  const minf = box('minf', fbox('vmhd', 0, 1, Z(8)), box('dinf', fbox('dref', 0, 0, u32(1), fbox('url ', 0, 1))), stbl);
  const mdia = box('mdia', fbox('mdhd', 0, 0, u32(0), u32(0), u32(90000), u32(0), u16(0x55c4), u16(0)),
    fbox('hdlr', 0, 0, u32(0), str4('vide'), Z(12), str4('Video'), Z(1)), minf);
  const trak = box('trak', fbox('tkhd', 0, 3, u32(0), u32(0), u32(1), u32(0), u32(0), Z(8), Z(8), MTX, u32(w * 65536), u32(h * 65536)), mdia);
  const moov = box('moov', fbox('mvhd', 0, 0, u32(0), u32(0), u32(1000), u32(0), u32(0x10000), u16(0x100), Z(10), MTX, Z(24), u32(2)),
    trak, box('mvex', fbox('trex', 0, 0, u32(1), u32(1), u32(0), u32(0), u32(0))));
  return cat(box('ftyp', str4('isom'), u32(0x200), str4('isom'), str4('iso6'), str4('avc1'), str4('mp41')), moov);
}
function mp4Frag(seq, dts, dur, key, data) {
  const head = off => box('moof', fbox('mfhd', 0, 0, u32(seq)), box('traf', fbox('tfhd', 0, 0x20000, u32(1)),
    fbox('tfdt', 1, 0, u32(Math.floor(dts / 4294967296)), u32(dts >>> 0)),
    fbox('trun', 0, 0x701, u32(1), u32(off), u32(dur), u32(data.length), u32(key ? 0x2000000 : 0x1010000))));
  const moof = head(head(0).length + 8);
  return cat(moof, u32(data.length + 8), str4('mdat'), data);
}
function annexB(b) {  // NAL-блоки між стартовими кодами 00 00 01 / 00 00 00 01
  const out = []; let s = -1, i = 0;
  while (i + 2 < b.length) {
    if (b[i] === 0 && b[i + 1] === 0 && b[i + 2] === 1) {
      if (s >= 0) { let e = i; while (e > s && b[e - 1] === 0) e--; out.push(b.subarray(s, e)); }
      i += 3; s = i;
    } else i++;
  }
  if (s >= 0 && s < b.length) out.push(b.subarray(s));
  return out;
}
function h264Play(v, url, done) {
  const ctrl = new AbortController(), q = [];
  let ms = null, sb = null, size = '', seq = 1, dts = 0, prev = null, ended = false;
  const finish = e => { if (ended) return; ended = true; ctrl.abort(); done(e); };
  const pump = () => {
    if (!sb || sb.updating) return;
    const b = v.buffered;
    if (b.length) {
      const end = b.end(b.length - 1);
      if (end - v.currentTime > 0.8) v.currentTime = Math.max(b.start(b.length - 1), end - 0.15);  // наздогнати живе
      if (v.paused) v.play().catch(() => { });
      if (end - b.start(0) > 40) { sb.remove(0, end - 20); return; }  // не тримати в пам'яті більше 40 с
    }
    if (q.length) try { sb.appendBuffer(q.shift()); } catch (e) { finish(e); }
  };
  const frame = (d, w, h, ts, key) => {
    let sps, pps; const parts = [];
    for (const n of annexB(d)) { const t = n[0] & 31; if (t === 7) sps = n; else if (t === 8) pps = n; else if (t !== 9) parts.push(u32(n.length), n); }
    if (key && sps && pps && size !== w + 'x' + h) {
      if (sb) { finish(null); return; }  // нова роздільність — почати наново
      const mime = 'video/mp4; codecs="avc1.' + [...sps.subarray(1, 4)].map(x => x.toString(16).padStart(2, '0')).join('') + '"';
      if (!MSrc.isTypeSupported(mime)) { const e = new Error(mime); e.fatal = true; throw e; }
      sb = ms.addSourceBuffer(mime);
      sb.mode = 'segments';
      sb.addEventListener('updateend', pump);
      sb.addEventListener('error', () => { const e = new Error('помилка розкодування'); e.fatal = !prev || seq < 3; finish(e); });
      q.push(mp4Init(sps, pps, w, h)); size = w + 'x' + h;
    }
    if (!sb) return;
    const smp = cat(...parts);
    if (prev) {  // тривалість кадру відома, лише коли прийшов наступний
      let dur = ((ts - prev.ts) >>> 0) * 90; if (dur <= 0 || dur > 450000) dur = 6000;
      q.push(mp4Frag(seq++, dts, dur, prev.key, prev.smp)); dts += dur;
    }
    prev = { ts, key, smp };
    if (q.length > 60) q.splice(1, q.length - 31);  // браузер не встигає — викинути старе (не початок)
    pump();
  };
  (async () => {
    ms = new MSrc();
    v.disableRemotePlayback = true;  // для ManagedMediaSource на iPhone
    v.muted = true; v.playsInline = true;
    v.src = URL.createObjectURL(ms);
    await new Promise(r => ms.addEventListener('sourceopen', r, { once: true }));
    const r = await fetch(url, { signal: ctrl.signal, headers: { 'X-Requested-With': 'ipcam' } });
    if (!r.ok) throw new Error('HTTP ' + r.status);
    const rd = r.body.getReader();
    let buf = Z(0);
    for (;;) {
      const { value, done: fin } = await rd.read(); if (fin) break;
      buf = buf.length ? cat(buf, value) : value;
      while (buf.length >= 16) {
        const dv = new DataView(buf.buffer, buf.byteOffset, 16), n = dv.getUint32(0);
        if (buf.length < 16 + n) break;
        frame(buf.subarray(16, 16 + n), dv.getUint16(4), dv.getUint16(6), dv.getUint32(8), buf[12] === 1);
        if (ended) return;
        buf = buf.subarray(16 + n);
      }
    }
    finish(null);
  })().catch(e => { if (e.name !== 'AbortError') finish(e); else finish(null); });
  return { stop() { ended = true; ctrl.abort(); try { if (ms && ms.readyState === 'open') ms.endOfStream(); } catch (e) { } v.removeAttribute('src'); v.load(); } };
}
function ovlClock() { if (ST) $('#liveOvl').textContent = ST.name + '\n' + new Date().toLocaleString('uk-UA'); }
setInterval(ovlClock, 1000);

let aud = null;
async function listen() {
  if (aud) { aud.stop(); return; }
  const AC = window.AudioContext || window.webkitAudioContext;
  const ac = new AC(), ctrl = new AbortController();
  aud = { stop() { ctrl.abort(); ac.close(); aud = null; $('#listenBtn').classList.remove('primary'); label($('#listenBtn'), 'spk', 'Слухати'); } };
  $('#listenBtn').classList.add('primary'); label($('#listenBtn'), 'spk-on', 'Стоп');
  try {
    const r = await fetch('/api/audio.pcm', { signal: ctrl.signal, headers: { 'X-Requested-With': 'ipcam' } });
    if (!r.ok) throw new Error(r.status === 404 ? 'Звук вимкнено' : 'HTTP ' + r.status);
    const rate = +r.headers.get('X-Sample-Rate') || 16000, rd = r.body.getReader();
    let t = 0, rest = new Uint8Array(0);
    for (;;) {
      const { value, done } = await rd.read(); if (done) break;
      const buf = new Uint8Array(rest.length + value.length); buf.set(rest); buf.set(value, rest.length);
      const n = buf.length >> 1; rest = buf.slice(n * 2); if (!n) continue;
      const dv = new DataView(buf.buffer, 0, n * 2), ab = ac.createBuffer(1, n, rate), ch = ab.getChannelData(0);
      for (let i = 0; i < n; i++) ch[i] = dv.getInt16(i * 2, true) / 32768;
      const src = ac.createBufferSource(); src.buffer = ab; src.connect(ac.destination);
      const now = ac.currentTime;
      if (t < now + 0.04 || t > now + 0.8) t = now + 0.15;  // запас від ривків мережі
      src.start(t); t += n / rate;
    }
  } catch (e) { if (e.name !== 'AbortError') toast(e.message, true); }
  if (aud) aud.stop();
}

async function snap() {
  try {
    const r = await fetch('/snapshot.jpg?t=' + Date.now(), { headers: { 'X-Requested-With': 'ipcam' } });
    if (!r.ok) throw new Error('Знімок не вдався: HTTP ' + r.status);
    const blob = await r.blob(), u = URL.createObjectURL(blob), a = el('a', { href: u, download: (CFG.hostname || 'camera') + '-' + new Date().toISOString().replace(/[:.]/g, '-') + '.jpg' });
    document.body.append(a); a.click(); a.remove(); setTimeout(() => URL.revokeObjectURL(u), 5000);
    galAdd(blob).catch(() => { });
  } catch (e) { toast(e.message, true); }
}

// ---------------------------------------------------------------- Wi-Fi
async function scanWifi(ev) {
  if (ev) ev.preventDefault();  // кнопка всередині <label> — без цього клік іде ще й у поле
  const b = ev && ev.currentTarget, box = $('#wifiFound');
  if (b) { b.disabled = true; b.textContent = '…'; }
  box.classList.remove('hidden'); box.innerHTML = '<div class="muted">Шукаю мережі… (2–3 с)</div>';
  try {
    const l = await api('/api/wifi/scan', { timeout: 30000 });
    box.innerHTML = '';
    if (!l.length) box.append(el('div', { class: 'muted' }, 'Мереж не знайдено. Натисніть «Пошук» ще раз або введіть назву вручну.'));
    for (const w of l) {
      box.append(el('button', { type: 'button', class: 'wnet', onclick: () => pickWifi(w) },
        el('b', null, w.ssid), el('span', { class: 'muted' }, bars(w.rssi), ` ${w.rssi} дБм · канал ${w.ch}${w.open ? ' · відкрита' : ''}`)));
    }
  } catch (e) { box.innerHTML = ''; box.append(el('div', { class: 'muted' }, 'Пошук не вдався: ' + e.message)); }
  if (b) { b.disabled = false; label(b, 'refresh', 'Пошук'); }
}
function pickWifi(w) {
  const i = $('[data-k=wifi_ssid]'); i.value = w.ssid; i.dispatchEvent(new Event('change'));
  for (const x of $$('#wifiFound .wnet')) x.classList.toggle('sel', x.firstChild.textContent === w.ssid);
  const p = $('[data-k=wifi_pass]');
  if (w.open) toast(`Вибрано «${w.ssid}» (відкрита мережа). Натисніть «Застосувати й зберегти».`);
  else { toast(`Вибрано «${w.ssid}». Введіть пароль мережі й натисніть «Застосувати й зберегти».`); p.focus(); }
}

// ---------------------------------------------------------------- система
function waitBack(msg) {
  toast(msg); setPlay(false);
  let n = 0;
  const t = setInterval(async () => {
    n++;
    try { const r = await fetch('/api/status', { cache: 'no-store' }); if (r.ok && n > 2) { clearInterval(t); location.reload(); } } catch (e) { }
    if (n > 45) { clearInterval(t); toast('Камера не відповідає — перевірте живлення й мережу', true); }
  }, 2000);
}

function ota() {
  const f = $('#otaFile').files[0];
  if (!f) return toast('Оберіть файл прошивки .bin', true);
  if (!confirm(`Оновити прошивку файлом «${f.name}» (${kb(f.size)})?`)) return;
  const x = new XMLHttpRequest(), pr = $('#otaProg');
  pr.classList.remove('hidden'); $('#otaBtn').disabled = true; setPlay(false);
  x.upload.onprogress = e => { if (e.lengthComputable) pr.firstElementChild.style.width = (e.loaded / e.total * 100) + '%'; };
  x.onload = () => {
    let j = {}; try { j = JSON.parse(x.responseText); } catch (e) { }
    if (x.status === 200 && j.ok) waitBack('Прошивку записано, камера перезапускається…');
    else { toast('Оновлення не вдалося: ' + (j.error || x.status), true); $('#otaBtn').disabled = false; }
  };
  x.onerror = () => { toast('З’єднання обірвалося під час оновлення', true); $('#otaBtn').disabled = false; };
  x.open('POST', '/api/ota'); x.setRequestHeader('X-Requested-With', 'ipcam'); x.setRequestHeader('Content-Type', 'application/octet-stream');
  x.send(f);
}

// ---------------------------------------------------------------- вкладки
// Меню за зразком ESP32CAM-ONVIF: Панель · Камера · Мережа · Події · Налаштування; усередині групи — підвкладки
const GROUPS = {
  live: [['live', 'Перегляд']],
  cam: [['video', 'Відео'], ['image', 'Зображення'], ['audio', 'Звук']],
  net: [['net', 'Wi-Fi і служби'], ['bridge', 'Міст'], ['integr', 'Інтеграції'], ['conn', 'Підключення']],
  events: [['events', 'Журнал']],
  sys: [['sys', 'Система']],
};
const lastSub = {};
function groupOf(t) { for (const g in GROUPS) if (GROUPS[g].some(x => x[0] === t)) return g; return 'live'; }
let logT = 0;
function setTab(t) {
  if (!$('#tab-' + t)) t = 'live';
  tab = t;
  const g = groupOf(t);
  lastSub[g] = t;
  for (const a of $$('nav a')) a.classList.toggle('on', a.dataset.group === g);
  const sn = $('#subnav');
  sn.classList.toggle('hidden', GROUPS[g].length < 2);
  sn.replaceChildren(...GROUPS[g].map(([id, name]) => el('a', { class: id === t ? 'on' : '', onclick: () => setTab(id) }, name)));
  clearInterval(logT);
  if (t === 'events') logT = setInterval(loadLog, 5000);
  for (const s of $$('.tab')) s.classList.toggle('on', s.id === 'tab-' + t);
  $('#nav').classList.remove('open');
  if (location.hash !== '#' + t) history.replaceState(null, '', '#' + t);
  setPlay(t === 'live');
  setTab.once = true;
  if (typeof sideSync === 'function') sideSync();
  if (t === 'events') loadLog();
  if (t === 'sys' && ST) { renderSys(); updPoll(); }
  if (t === 'conn' && ST) renderConn();
  if (t === 'bridge' && ST) renderBridge();
}
async function loadLog() {
  try { const r = await fetch('/api/log', { headers: { 'X-Requested-With': 'ipcam' } }); const l = $('#log'); l.textContent = await r.text(); l.scrollTop = l.scrollHeight; } catch (e) { }
}

// ---------------------------------------------------------------- вхід і перше налаштування
function showGate(id) {
  $('#loading').classList.add('hidden');
  $('#app').classList.add('hidden'); $('#gate').classList.remove('hidden');
  for (const f of ['#loginForm', '#setupForm', '#setupDone']) $(f).classList.toggle('hidden', f !== id);
  setPlay(false); clearTimeout(pollT);
}
function showLogin() { showGate('#loginForm'); $('#loginForm [name=pass]').focus(); }
let setupShown = false;
function showSetup() {
  showGate('#setupForm');
  if (setupShown) return; setupShown = true;
  setupScan();
}
async function setupScan() {
  const s = $('#setupSsid'); s.innerHTML = '<option value="">— шукаю мережі… —</option>';
  try {
    const l = await api('/api/wifi/scan'); s.innerHTML = '';
    for (const w of l) s.append(el('option', { value: w.ssid }, `${w.ssid}  (${w.rssi} дБм${w.open ? ', відкрита' : ''})`));
    if (!l.length) s.append(el('option', { value: '' }, '— мереж не знайдено —'));
  } catch (e) { s.innerHTML = '<option value="">— пошук не вдався —</option>'; }
  s.append(el('option', { value: '*' }, 'Інша мережа…'));
  s.dispatchEvent(new Event('change'));
}

async function startApp() {
  $('#loading').classList.add('hidden');
  $('#gate').classList.add('hidden'); $('#app').classList.remove('hidden');
  try {
    ST = await api('/api/status');
    if (!ST.authed) return showLogin();
    await loadCfg(); buildForms(); fillForms(); fsSig = fsSigNow();
    render(); setTab(location.hash.slice(1) || 'live'); poll();
  } catch (e) { fail(e); }
}

async function boot() {
  try {
    const s = await api('/api/status');
    for (const e of $$('.devname')) e.textContent = s.name;
    if (s.setup) { $('#setupForm [name=devname]').value = s.name; showSetup(); }
    else if (!s.authed) showLogin();
    else startApp();
  } catch (e) {
    if (e.message !== 'auth') { const m = $('#loadMsg'); if (m) m.textContent = 'Камера не відповідає — повторюю… (' + e.message + ')'; setTimeout(boot, 2500); }
  }
}

// ---------------------------------------------------------------- події
$('#loginForm').addEventListener('submit', async e => {
  e.preventDefault(); const f = e.target;
  $('#loginErr').textContent = '';
  try { await post('/api/login', { user: f.user.value.trim(), pass: f.pass.value }); f.pass.value = ''; startApp(); }
  catch (er) { $('#loginErr').textContent = er.message === 'auth' ? 'Потрібне перше налаштування' : er.message; }
});
$('#setupSsid').addEventListener('change', e => $('#setupSsidOtherWrap').classList.toggle('hidden', e.target.value !== '*'));
$('#setupScan').addEventListener('click', setupScan);
$('#setupForm').addEventListener('submit', async e => {
  e.preventDefault(); const f = e.target, err = $('#setupErr');
  err.textContent = '';
  if (f.admin_pass.value !== f.admin_pass2.value) return err.textContent = 'Паролі не збігаються';
  let ssid = f.wifi_ssid.value; if (ssid === '*') ssid = $('#setupSsidOther').value.trim();
  try {
    const r = await post('/api/setup', { devname: f.devname.value.trim(), admin_pass: f.admin_pass.value, wifi_ssid: ssid, wifi_pass: f.wifi_pass.value });
    if (!ssid) return startApp();
    $('#doneSsid').textContent = ssid; $('#doneAp').textContent = r.ap || 'IPCam-…';
    const u = 'http://' + r.hostname + '.local'; $('#doneLink').textContent = u; $('#doneLink').href = u;
    showGate('#setupDone');
  } catch (er) { err.textContent = er.message; }
});
$('#logoutBtn').addEventListener('click', async () => { try { await post('/api/logout'); } catch (e) { } showLogin(); });
$('#menuBtn').addEventListener('click', () => $('#nav').classList.toggle('open'));
for (const a of $$('nav a')) a.addEventListener('click', () => setTab(lastSub[a.dataset.group] || GROUPS[a.dataset.group][0][0]));
$('#saveBtn').addEventListener('click', async () => { try { await flush(); await post('/api/save'); setDirty(false); toast('Збережено в пам’ять камери'); } catch (e) { fail(e); } });
$('#revertBtn').addEventListener('click', async () => { try { await post('/api/revert'); await loadCfg(); setDirty(false); toast('Повернуто збережені налаштування'); } catch (e) { fail(e); } });
$('#listenBtn').addEventListener('click', listen);
$('#snapBtn').addEventListener('click', snap);
$('#ledBtn').addEventListener('click', () => {
  const on = ST && ST.light ? ST.light.on : !!CFG.led_mode, v = on ? 0 : 1;
  if (CFG.led_mode === 2) toast(`Автоматику вимкнено: ліхтарик ${v ? 'увімкнено' : 'вимкнено'} вручну. Повернути «Авто» — Зображення → Ліхтарик → Режим`);
  change(FIELD.led_mode, v); fillForms();
  $('#ledBtn').classList.toggle('primary', !!v); $('#ledBtn').classList.remove('auto');
});
$('#fsBtn').addEventListener('click', () => {
  const v = $('#viewer'), d = document;
  if (d.fullscreenElement || d.webkitFullscreenElement) return (d.exitFullscreen || d.webkitExitFullscreen).call(d);
  const go = v.requestFullscreen || v.webkitRequestFullscreen;
  // iPhone не дає справжній повний екран для зображення — розтягуємо в межах вікна (повторне натискання повертає)
  if (go && !v.classList.contains('pseudofs')) { const r = go.call(v); if (r && r.catch) r.catch(() => v.classList.add('pseudofs')); }
  else v.classList.toggle('pseudofs');
});
for (const b of $$('.netApply')) b.addEventListener('click', async () => {
  const p = netPending;
  if (!Object.keys(p).length) return toast('Змін у мережі немає');
  // міст і інтеграції мережі камери не чіпають — питати нема про що
  if (Object.keys(p).some(k => !/^(relay_|h264_alias$|mqtt_)/.test(k)) && !confirm('Застосувати мережеві налаштування? З’єднання з камерою може перерватися.')) return;
  try {
    const r = await post('/api/config', Object.assign({}, p, { save: true }));
    netPending = {}; toast('Збережено. ' + (r.net ? 'Камера перепід’єднується до мережі…' : ''));
    if (p.http_port) toast('Новий порт веб-меню запрацює після перезавантаження');
    loadCfg();
  } catch (e) { fail(e); loadCfg(); }
});
$('#pwBtn').addEventListener('click', async () => {
  const a = $('#pw1').value, b = $('#pw2').value;
  if (a.length < 6) return toast('Пароль — щонайменше 6 знаків', true);
  if (a !== b) return toast('Паролі не збігаються', true);
  try { await post('/api/config', { admin_pass: a, save: true }); $('#pw1').value = $('#pw2').value = ''; toast('Пароль змінено й збережено'); } catch (e) { fail(e); }
});
$('#syncTimeBtn').addEventListener('click', async () => { try { await post('/api/time', { utc: Math.round(Date.now() / 1000) }); toast('Час камери встановлено'); poll(); } catch (e) { fail(e); } });
$('#otaBtn').addEventListener('click', ota);
$('#updChk').addEventListener('click', () => updDo('check'));
$('#updIns').addEventListener('click', () => {
  if (!confirm(`Оновити камеру до версії ${UPD.latest}? Файл завантажить сама камера; відео зникне на 1–2 хвилини.${ST && ST.dirty ? ' Незбережені зміни налаштувань зникнуть.' : ''}`)) return;
  setPlay(false); updDo('install');
});
$('#importFile').addEventListener('change', async e => {
  const f = e.target.files[0]; if (!f) return;
  if (!confirm(`Відновити налаштування з «${f.name}»? Камера перезавантажиться.`)) return;
  try { await api('/api/import', { method: 'POST', body: await f.text(), headers: { 'Content-Type': 'application/json' } }); waitBack('Налаштування відновлено, перезавантаження…'); } catch (er) { fail(er); }
  e.target.value = '';
});
$('#rebootBtn').addEventListener('click', async () => { if (!confirm('Перезавантажити камеру?')) return; try { await post('/api/reboot'); waitBack('Перезавантаження…'); } catch (e) { fail(e); } });
$('#factoryBtn').addEventListener('click', async () => {
  if (!confirm('Скинути ВСІ налаштування до заводських? Пароль і Wi-Fi теж буде стерто — камера ввімкне точку доступу для першого налаштування.')) return;
  if (!confirm('Точно скинути?')) return;
  try { await post('/api/factory'); toast('Налаштування стерто. Під’єднайтеся до точки доступу IPCam-… і відкрийте http://192.168.4.1', true); } catch (e) { fail(e); }
});
$('#logBtn').addEventListener('click', loadLog);
// ---------------------------------------------------------------- перегляд: фільтри, галерея, гарячі клавіші, вікно поверх (PiP)
// Усе це працює лише в браузері: камера нічого не знає про фільтри й галерею (ESP32CAM-ONVIF має те саме в app.js).
const FLT = [
  ['brightness', 'Яскравість', 0, 200, 100, '%'], ['contrast', 'Контраст', 0, 200, 100, '%'], ['saturate', 'Насиченість', 0, 200, 100, '%'],
  ['hue-rotate', 'Відтінок', 0, 360, 0, '°'], ['blur', 'Розмиття', 0, 10, 0, 'px'], ['grayscale', 'Чорно-біле', 0, 100, 0, '%'],
  ['sepia', 'Сепія', 0, 100, 0, '%'], ['invert', 'Негатив', 0, 100, 0, '%'],
];
let fltVal = {};
try { fltVal = JSON.parse(localStorage.ipcamFilters || '{}'); } catch (e) { fltVal = {}; }
function fltCss() {
  return FLT.map(f => { const v = fltVal[f[0]] ?? f[4]; return v === f[4] ? '' : `${f[0]}(${v}${f[5] === '%' ? '%' : f[5]})`; }).filter(Boolean).join(' ') || 'none';
}
function fltApply() {
  const css = fltCss();
  for (const e of $$('#viewer img, #viewer video, #imgPreview, #imgPreviewVid, #vidPreview, #vidPreviewVid')) e.style.filter = css;
  const b = $('#imgBtn');
  b.classList.toggle('has', css !== 'none');  // крапка: діє фільтр перегляду (видно й коли панелі закриті)
  b.dataset.flt = css !== 'none' ? ' Зараз діють фільтри перегляду: ' + css + '.' : '';
  b.title = 'Налаштування зображення: ліворуч від відео — яскравість, контраст, фільтри; праворуч — експозиція, баланс білого.' + b.dataset.flt;
}
function fltBuild() {
  const f = $('#fltForm'); f.replaceChildren();
  for (const [k, l, a, b, d, u] of FLT) {
    const v = fltVal[k] ?? d, out = el('span', { class: 'v' }, v + u),
      inp = el('input', { type: 'range', min: a, max: b, step: 1, value: v });
    inp.addEventListener('input', () => {
      fltVal[k] = +inp.value; out.textContent = inp.value + u; fltApply();
      try { localStorage.ipcamFilters = JSON.stringify(fltVal); } catch (e) { }
    });
    f.append(el('label', { class: 'row' }, el('span', null, l), el('span', { class: 'ctl' }, inp, out)));
  }
}
$('#fltReset').addEventListener('click', () => { fltVal = {}; try { delete localStorage.ipcamFilters; } catch (e) { } fltBuild(); fltApply(); });
fltBuild();
fltApply();
// фільтр треба повторювати, коли потік замінює елемент (перемикання MJPEG ↔ H.264, зміна вкладки)
setInterval(() => { const css = fltCss(); const v = $('#viewer img'); if (v && v.style.filter !== (css === 'none' ? '' : css) && css !== 'none') fltApply(); }, 2000);

// галерея знімків: IndexedDB, до 50 штук, найстаріші видаляються
const GAL_MAX = 50;
function galDb() {
  return new Promise((res, rej) => {
    const r = indexedDB.open('ipcam-gallery', 1);
    r.onupgradeneeded = () => r.result.createObjectStore('snaps', { keyPath: 'id', autoIncrement: true });
    r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error);
  });
}
const idbReq = rq => new Promise((res, rej) => { rq.onsuccess = () => res(rq.result); rq.onerror = () => rej(rq.error); });
async function galAdd(blob) {
  const db = await galDb(), st = () => db.transaction('snaps', 'readwrite').objectStore('snaps');
  await idbReq(st().add({ ts: Date.now(), blob }));
  const keys = await idbReq(st().getAllKeys());
  for (const k of keys.slice(0, Math.max(0, keys.length - GAL_MAX))) await idbReq(st().delete(k));
  if (!$('#galPanel').classList.contains('hidden')) galShow();
}
async function galShow() {
  const g = $('#galGrid'); g.replaceChildren();
  let all = [];
  try { const db = await galDb(); all = await idbReq(db.transaction('snaps').objectStore('snaps').getAll()); } catch (e) { g.append(el('div', { class: 'muted' }, 'Галерея недоступна в цьому браузері: ' + e.message)); return; }
  $('#galCount').textContent = all.length ? `(${all.length})` : '';
  if (!all.length) g.append(el('div', { class: 'muted' }, 'Знімків ще немає. Натисніть «Знімок» або S.'));
  for (const s of all.reverse()) {
    const u = URL.createObjectURL(s.blob), d = new Date(s.ts);
    const img = el('img', { src: u, alt: '', title: 'Відкрити в повному розмірі' });
    img.addEventListener('click', () => window.open(u, '_blank'));
    const del = el('button', { type: 'button', title: 'Видалити' }, '✕');
    del.addEventListener('click', async () => { try { const db = await galDb(); await idbReq(db.transaction('snaps', 'readwrite').objectStore('snaps').delete(s.id)); } catch (e) { } galShow(); });
    const dl = el('a', { href: u, download: (CFG && CFG.hostname || 'camera') + '-' + d.toISOString().replace(/[:.]/g, '-') + '.jpg', title: 'Завантажити' }, '⭳');
    g.append(el('figure', null, img, el('figcaption', null, d.toLocaleString('uk-UA'), el('span', null, dl, ' ', del))));
  }
}
function galToggle(on) {
  const p = $('#galPanel'), open = on ?? p.classList.contains('hidden');
  p.classList.toggle('hidden', !open); if (open) galShow();
}
$('#galBtn').addEventListener('click', () => galToggle());
$('#galClose').addEventListener('click', () => galToggle(false));
$('#galClear').addEventListener('click', async () => {
  if (!confirm('Видалити всі знімки з галереї цього браузера?')) return;
  try { const db = await galDb(); await idbReq(db.transaction('snaps', 'readwrite').objectStore('snaps').clear()); } catch (e) { }
  galShow();
});

// профілі налаштувань: набір відео- й зображувальних полів під назвою; лежать у браузері (localStorage)
let profiles = {};
try { profiles = JSON.parse(localStorage.ipcamProfiles || '{}'); } catch (e) { profiles = {}; }
const PROF_SKIP = new Set(['codec_note']);
function profKeys() { return [...G.video, ...(G.image || [])].map(f => f.k).filter(k => k && !PROF_SKIP.has(k) && CFG && k in CFG); }
function profRender() {
  const box = $('#profList'); if (!box) return; box.replaceChildren();
  const names = Object.keys(profiles);
  if (!names.length) box.append(el('span', { class: 'muted' }, 'Профілів ще немає.'));
  for (const n of names) {
    const ap = el('button', { type: 'button', title: 'Застосувати до камери' }, n), del = el('button', { type: 'button', title: 'Видалити профіль' }, '✕');
    ap.addEventListener('click', () => {
      const p = profiles[n]; if (!p) return;
      for (const k in p) if (k in CFG) CFG[k] = pending[k] = p[k];
      delete localStorage.fsMjpeg; fillForms(); fpsHint();
      clearTimeout(pendT); pendT = setTimeout(flush, 0);
      toast(`Профіль «${n}» застосовано — «Зберегти», щоб лишилось після перезапуску`);
    });
    del.addEventListener('click', () => { if (!confirm(`Видалити профіль «${n}»?`)) return; delete profiles[n]; profStore(); profRender(); });
    box.append(el('span', { class: 'prof' }, ap, del));
  }
}
function profStore() { try { localStorage.ipcamProfiles = JSON.stringify(profiles); } catch (e) { toast('Браузер не дав зберегти профіль: ' + e.message, true); } }
$('#profSave').addEventListener('click', () => {
  const n = $('#profName').value.trim();
  if (!n) return toast('Введіть назву профілю', true);
  if (!CFG) return;
  const p = {}; for (const k of profKeys()) p[k] = CFG[k];
  if (profiles[n] && !confirm(`Профіль «${n}» уже є — замінити?`)) return;
  profiles[n] = p; profStore(); profRender(); $('#profName').value = ''; toast(`Профіль «${n}» збережено (${Object.keys(p).length} налаштувань)`);
});
setTimeout(profRender, 0);

// колонки вкладки «Перегляд»: ліворуч налаштування зображення камери, праворуч фільтри/галерея/довідка — відео завжди на виду
function sideSync() {
  const open = !$('#imgSide').classList.contains('hidden');
  for (const id of ['#imgLive2', '#viewSide']) { const e = $(id); if (e.classList.contains('hidden') === open) e.classList.toggle('hidden', !open); }  // права половина — разом із лівою
  const g = $('#liveGrid'); g.classList.toggle('l', open); g.classList.toggle('r', open);
  // заливка кнопки = її панелі зараз відкриті; закриті — кнопка звичайна
  $('#imgBtn').classList.toggle('primary', open);
  $('#galBtn').classList.toggle('primary', !$('#galPanel').classList.contains('hidden'));
  liveFit();
}

// Вкладка «Панель» завжди вміщується в вікно без прокрутки: висота сітки = вільна висота вікна, відео займає залишок (з полями
// без обрізання), бічні панелі масштабуються (CSS zoom), якщо в повній величині не влазять. Вужче за 900 px — звичайна колонка.
let fitSig = '';
function liveFit() {
  const g = $('#liveGrid'), wide = tab === 'live' && innerWidth >= 900;
  document.body.classList.toggle('livefit', wide);
  if (!wide) {
    fitSig = '';
    g.style.removeProperty('--liveH');
    for (const e of $$('.sidein')) e.style.zoom = '';
    return;
  }
  if (scrollY) scrollTo(0, 0);
  const H = Math.max(240, Math.floor(innerHeight - g.getBoundingClientRect().top - 12));
  g.style.setProperty('--liveH', H + 'px');
  const sig = [H, innerWidth];
  const sides = [];
  for (const a of [$('#imgSide'), $('#viewSide')]) {
    const inn = a.firstElementChild;
    if (a.classList.contains('hidden')) { inn.style.zoom = ''; continue; }
    inn.style.zoom = '';  // природна величина (без масштабу)
    const nat = inn.scrollHeight, z = Math.max(0.3, Math.min(1, H / nat));
    sides.push([inn, z]);
    sig.push(Math.round(nat));
  }
  for (const [inn, z] of sides) { if (z < 1) inn.style.zoom = z; }  // блок сам заповнює колонку, текст перетікає ширше
  fitSig = sig.join();
}
let fitRaf = 0;
function liveFitSoon() { if (!fitRaf) fitRaf = requestAnimationFrame(() => { fitRaf = 0; liveFit(); }); }
addEventListener('resize', liveFitSoon);
setInterval(() => { if (document.body.classList.contains('livefit')) liveFit(); }, 1000);  // підхоплює зміни висоти панелей (рядки, що з'являються/зникають)

// «Налаштування» відкриває обидві сторони разом: ліворуч зображення й фільтри, праворуч експозиція й баланс білого
function imgSideToggle(on) {
  const p = $('#imgSide'), open = on ?? p.classList.contains('hidden');
  p.classList.toggle('hidden', !open);
  try { localStorage.ipcamImgPanel = open ? '1' : '0'; } catch (e) { }
  sideSync();
}
$('#imgBtn').addEventListener('click', () => imgSideToggle());
$('#imgSideClose').addEventListener('click', () => imgSideToggle(false));
$('#imgSideAll').addEventListener('click', () => setTab('image'));
new MutationObserver(sideSync).observe($('#liveGrid'), { attributes: true, attributeFilter: ['class'], subtree: true });
// панелі розкривні: типово закриті; що користувач відкрив, те й запам'ятовується
if (localStorage.ipcamImgPanel === '1') $('#imgSide').classList.remove('hidden');
sideSync();

// відео в маленькому вікні поверх інших: потік (MJPEG-картинку чи H.264-відео) перемальовується на canvas і віддається як відео
let pipState = null;
async function pip() {
  if (document.pictureInPictureElement) { await document.exitPictureInPicture(); return; }
  if (!document.pictureInPictureEnabled || !HTMLCanvasElement.prototype.captureStream) return toast('Цей браузер не вміє «вікно поверх інших»', true);
  const src = [$('#liveVid'), $('#liveImg')].find(e => e && !e.classList.contains('hidden') && (e.videoWidth || e.naturalWidth));
  if (!src) return toast('Спершу запустіть відео (кнопка «Відео»)', true);
  const c = document.createElement('canvas'), x = c.getContext('2d'), v = document.createElement('video');
  v.className = 'pipvid'; v.muted = true; v.playsInline = true; document.body.append(v);
  const draw = () => {
    const w = src.videoWidth || src.naturalWidth, h = src.videoHeight || src.naturalHeight;
    if (!w) return; if (c.width !== w) { c.width = w; c.height = h; }
    x.filter = fltCss() === 'none' ? 'none' : fltCss(); x.drawImage(src, 0, 0, w, h);
  };
  draw(); const timer = setInterval(draw, 40);
  v.srcObject = c.captureStream(25);
  try {
    await v.play(); await v.requestPictureInPicture();
    pipState = { v, timer };
    v.addEventListener('leavepictureinpicture', () => { clearInterval(timer); v.srcObject = null; v.remove(); pipState = null; }, { once: true });
  } catch (e) { clearInterval(timer); v.remove(); toast('Не вдалося відкрити вікно: ' + e.message, true); }
}
$('#pipBtn').addEventListener('click', pip);

// гарячі клавіші (поки фокус не в полі введення)
function keysToggle(on) { const p = $('#keysPanel'); p.classList.toggle('hidden', on === undefined ? !p.classList.contains('hidden') : !on); }
$('#keysClose').addEventListener('click', () => keysToggle(false));
document.addEventListener('keydown', e => {
  if (e.ctrlKey || e.metaKey || e.altKey) return;
  const t = e.target, typing = t && (/^(INPUT|TEXTAREA|SELECT)$/.test(t.tagName) || t.isContentEditable);
  if (typing || !ST) return;
  // за фізичною клавішею (e.code), щоб працювало в українській і російській розкладці
  const onLive = tab === 'live', key = e.code.startsWith('Key') ? e.code.slice(3).toLowerCase() : e.code === 'Space' ? ' ' : e.code === 'Slash' && e.shiftKey ? '?' : e.key === '?' ? '?' : e.key;
  if (key === 'Escape') { for (const id of ['#galPanel', '#keysPanel']) $(id).classList.add('hidden'); imgSideToggle(false); return; }
  if (key === '?') { keysToggle(); e.preventDefault(); return; }
  if (key === 'g') { if (!onLive) setTab('live'); galToggle(); return; }
  if (!onLive) return;
  if (key === 's') snap();
  else if (key === 'k') $('#fsBtn').click();
  else if (key === 'f') $('#ledBtn').click();
  else if (key === 'p') pip();
  else if (key === 'l') listen();
});
document.addEventListener('visibilitychange', () => { if (!document.hidden && ST) poll(); });
window.addEventListener('hashchange', () => setTab(location.hash.slice(1)));
boot();
