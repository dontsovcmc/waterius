"""
Портал настройки: обход всех страниц и файлов через AT-плату.

Ватериус в режиме настройки поднимает свою точку доступа и отдаёт с LittleFS
35 файлов. Проверяется не «страница открылась», а три разных утверждения, и
каждое ловит свою поломку:

* **файл доехал целиком** - образ LittleFS почти полон, и первым признаком
  переполнения будет обрезанный или отсутствующий файл, а не ошибка сборки;
* **статика совпадает байт в байт** с тем, что лежит в `ESP8266/data`, - это
  единственный способ заметить, что во флеш уехал старый образ: прошивка и
  файловая система шьются разными командами, и рассинхрон ничем больше не виден;
* **в html не осталось плейсхолдеров** - `%NAME%`, который прошивка не знает,
  остаётся в тексте как есть, и на странице его видит пользователь.

Байт в байт сверяются только статические файлы. Html идут через процессор
подстановки, поэтому их размер законно отличается от файла на диске, а сверять
их можно лишь с образом ровно той версии, что залита в устройство.
"""

from __future__ import annotations

import hashlib
import json
import re
import time
from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path
from typing import Any
from urllib.parse import urlencode

from loguru import logger

from .atboard import AtBoard, AtError, Response
from .constants import BRAND_NAME

HOST = '192.168.4.1'

# Строка прошивки о поднятой точке доступа. Имя точки содержит идентификатор
# чипа, поэтому в конфиге его не задать - только прочитать у устройства.
RE_AP_STARTED = re.compile(r'AP started on channel=(\d+) , ssid=(\S+)')

# Плейсхолдер шаблонизатора ESPAsyncWebServer. Регулярное выражение то же, что
# в тестах симулятора (simulator/test_simulator.js).
RE_PLACEHOLDER = re.compile(r'%[A-Za-z_][A-Za-z_0-9]*%')

# Страницы: адрес -> файл в образе. Зеркало обработчиков active_point.cpp.
# Одна страница отдаётся под несколькими адресами (страницы входов - с разными
# процессорами), поэтому таблица, а не список файлов.
PAGES: dict[str, str] = {
    '/': 'captive_portal_start.html',
    '/about.html': 'about.html',
    '/captive_portal.html': 'captive_portal.html',
    '/captive_portal_start.html': 'captive_portal_start.html',
    '/captive_portal_error.html': 'captive_portal_error.html',
    '/captive_portal_connected.html': 'captive_portal_connected.html',
    '/finish.html': 'finish.html',
    '/index.html': 'index.html',
    '/logs.html': 'logs.html',
    '/reset.html': 'reset.html',
    '/input/0/setup.html': 'input_setup.html',
    '/input/1/setup.html': 'input_setup.html',
    '/input/0/detect.html': 'input_detect.html',
    '/input/1/detect.html': 'input_detect.html',
    '/input/0/input_electro_detect.html': 'input_electro_detect.html',
    '/input/1/input_electro_detect.html': 'input_electro_detect.html',
    '/input/0/settings.html': 'input_settings.html',
    '/input/1/settings.html': 'input_settings.html',
    '/input/0/input_electro_settings.html': 'input_electro_settings.html',
    '/input/1/input_electro_settings.html': 'input_electro_settings.html',
    '/setup_send.html': 'setup_send.html',
    '/alarms.html': 'alarms.html',
    '/wifi_connect.html': 'wifi_connect.html',
    '/wifi_list.html': 'wifi_list.html',
    '/wifi_password.html': 'wifi_password.html',
    '/wifi_settings.html': 'wifi_settings.html',
}

# Обработчик есть, файла в образе нет. Проверено на живом устройстве: /start.html
# отвечает 404. Симулятор знает об этом же (simulator/test_simulator.js).
DEAD_ROUTES = ('/start.html',)

# Читаются без подстановки, поэтому сверяются с диском байт в байт.
FLAT_ASSETS = ('/favicon.ico',)

# Страница появилась не сразу: на прошивке младше указанной её просто нет, и
# 404 там - верный ответ, а не поломка. Версии взяты из истории файлов образа.
PAGE_SINCE: dict[str, tuple[int, int, int]] = {
    '/alarms.html': (2, 0, 47),      # тревоги (#202)
}

# GET-эндпоинты, которые можно дёргать без последствий. /api/turnoff и
# /api/start_connect намеренно не здесь: первый выключает режим настройки,
# второй начинает подключение к домашней сети.
API_URLS = ('/api/main_status', '/api/status/0', '/api/status/1', '/api/networks')


# Проверочные адреса ОС: (имя, путь, код, Location), зеркало active_point.cpp.
# Окно портала всплывает, только если вместо эталона ОС (204, «Success») пришёл редирект
PORTAL_URL = f'http://{HOST}'
PROBES: tuple[tuple[str, str, int, str | None], ...] = (
    ('connectivitycheck.gstatic.com', '/generate_204', 302, PORTAL_URL),      # Android
    ('captive.apple.com', '/hotspot-detect.html', 302, PORTAL_URL),           # iOS, macOS
    ('www.msftncsi.com', '/ncsi.txt', 302, PORTAL_URL),                       # Windows
    ('www.msftconnecttest.com', '/redirect', 302, PORTAL_URL),                # Windows
    ('www.msftconnecttest.com', '/connecttest.txt', 302, 'http://logout.net'),  # Windows 11
    ('detectportal.firefox.com', '/canonical.html', 302, PORTAL_URL),         # Firefox
    ('detectportal.firefox.com', '/success.txt', 302, PORTAL_URL),            # Firefox
    ('wpad', '/wpad.dat', 404, None),     # Windows спрашивает прокси без конца, если не 404
)

# Имён нет в прошивке: DNS портала обязан ловить любое
FOREIGN_NAMES = ('connectivitycheck.gstatic.com', 'captive.apple.com',
                 'example.com', 'waterius.ru')

# Посадочные страницы `/` (active_point.cpp, on_root)
LANDING_CONFIGURED = 'captive_portal.html'
LANDING_START = 'captive_portal_start.html'
LANDING_ERROR = 'captive_portal_error.html'
LANDING_CONNECTED = 'captive_portal_connected.html'

# Плашки /api/main_status, которые бывают только при factor1 == AUTO - том же
# признаке, по которому on_root выбирает страницу (get_api_main_status)
NEED_SETUP_CODES = {'2', '3'}
# при ошибке подключения про factor1 прошивка молчит
CONNECT_ERROR_CODE = '1'


def needs_setup(board: AtBoard) -> bool | None:
    """
    Не настроен ли холодный вход - тот же признак, по которому `on_root`
    выбирает посадочную страницу, но прочитанный из другого ответа.
    None - по ответу не понять: при ошибке подключения прошивка его не сообщает.
    """
    codes = {str(item.get('error')) for item in get_json(board, '/api/main_status')}
    if codes & NEED_SETUP_CODES:
        return True
    if CONNECT_ERROR_CODE in codes:
        return None
    return False


def landing_matches(body: bytes, name: str, data_dir: Path) -> bool:
    """
    Тело ответа - это файл `name` из образа. Плейсхолдеры файла допускают
    любую подстановку: у страницы ошибки есть процессор.
    """
    want = (data_dir / name).read_text(encoding='utf-8')
    parts = RE_PLACEHOLDER.split(want)
    pattern = '[^<>]*'.join(re.escape(part) for part in parts)
    return re.fullmatch(pattern, body.decode('utf-8', 'replace'), re.S) is not None


def landing_page(board: AtBoard, data_dir: Path, host: str = HOST) -> str | None:
    """Какую из посадочных страниц отдал `/`; None - ни одну."""
    answer = board.get('/', host)
    if answer.status != 200:
        return None
    for name in (LANDING_CONFIGURED, LANDING_START, LANDING_ERROR, LANDING_CONNECTED):
        if landing_matches(answer.body, name, data_dir):
            return name
    return None


class PortalError(Exception):
    pass


@dataclass
class Result:
    url: str
    status: int
    size: int
    expected: int | None = None      # размер файла в образе, если сверяемо
    same: bool | None = None         # совпал ли байт в байт
    placeholders: tuple[str, ...] = ()
    error: str = ''
    body: bytes = b''

    @property
    def ok(self) -> bool:
        return (not self.error and self.status == 200 and self.size > 0
                and self.same is not False and not self.placeholders)


def tree_version(root: Path) -> tuple[int, int, int] | None:
    """
    Версия прошивки в рабочем дереве - из platformio.ini.

    Нужна ровно для одного: сверять статику байт в байт можно лишь с образом
    той версии, что залита в устройство. Иначе тест ругался бы на каждое
    расхождение между веткой и прошивкой на столе.
    """
    text = (root / 'ESP8266' / 'platformio.ini').read_text(encoding='utf-8')
    m = re.search(r'firmware_version\s*=\s*.*?(\d+)\.(\d+)\.(\d+)', text)
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def _save(board: AtBoard, path: str, host: str, **params: str) -> dict:
    """
    Отправить форму портала и убедиться, что прошивка её приняла.

    Параметры - телом, как их шлют формы: из строки запроса значения настроек
    прошивка не принимает (`active_point_api.cpp`, from_form), хотя в `Apply N
    parameters` их и считает.

    Ответ - JSON; поле `errors` означает, что настройка не сохранена. Молча
    проглоченная ошибка здесь дороже всего: устройство останется в чужой сети,
    а тесты будут падать на пустом приёмнике.
    """
    body = urlencode(params).encode()
    try:
        answer = board.post(path, host, body=body)
    except AtError as err:
        # Пустой ответ - не «запрос не дошёл»: 28 сентября в логе устройства
        # были видны параметры формы, потерялся только ответ. Сохранения портала
        # идемпотентны, поэтому повтор ничего не портит
        logger.warning(f'{path}: {err}; повторяю')
        answer = board.post(path, host, body=body)
    if answer.status != 200:
        raise PortalError(f'{path}: код {answer.status}')
    try:
        data = json.loads(answer.text)
    except ValueError as err:
        raise PortalError(
            f'{path}: ответ не JSON ({err}): {answer.text[:120]}') from err
    if data.get('errors'):
        raise PortalError(f'{path}: прошивка не приняла настройки: {data["errors"]}')
    return data


def save_wifi(board: AtBoard, ssid: str, password: str, host: str = HOST) -> None:
    """Сеть, к которой Ватериус будет подключаться в рабочем режиме."""
    _save(board, '/api/save_connect', host, ssid=ssid, password=password)


def save_server(board: AtBoard, url: str, host: str = HOST) -> None:
    """
    Свой сервер - приёмник стенда.

    `http_on` обязателен в том же запросе: `http_url` прошивка сохраняет только
    при включённом флаге (`active_point_api.cpp`, `applySettings` сначала
    проходит по галочкам, потом по остальным полям).
    """
    _save(board, '/api/save', host, http_on='1', http_url=url)


def turnoff(board: AtBoard, host: str = HOST) -> None:
    """
    Выйти из режима настройки.

    Подключение к сети портал умеет и сам (`/api/start_connect`), но при смене
    сети ЕСП уводит свою точку на канал новой - и AT-плата теряет ту самую
    точку, через которую мы наблюдаем. Поэтому подключение оставляем обычному
    пробуждению: после `turnoff` прошивка перезапускается и выходит на связь
    уже по новым настройкам.
    """
    try:
        board.get('/api/turnoff', host)
    except AtError as err:
        logger.warning(f'портал не ответил на turnoff: {err}')
        return
    board.closed_at = time.monotonic()


def configure(board: AtBoard, ssid: str, password: str | None, url: str,
              host: str = HOST) -> None:
    """
    Весь этап настройки: сеть, сервер, выход из портала.

    password=None - сеть не трогать: устройство уже в ней, и пароль, которого
    стенд не знает, перезаписывать нечем.
    """
    if password is None:
        logger.info(f'портал: сеть {ssid} не трогаю, сервер {url}')
    else:
        logger.info(f'портал: сеть {ssid}, сервер {url}')
        save_wifi(board, ssid, password, host)
    save_server(board, url, host)
    turnoff(board, host)


def asset_urls(data_dir: Path) -> dict[str, Path]:
    """Статика образа: адрес -> файл. Список берётся с диска, а не из кода."""
    urls: dict[str, Path] = {}
    for folder in ('static', 'images'):
        for path in sorted((data_dir / folder).glob('*')):
            urls[f'/{folder}/{path.name}'] = path
    for url in FLAT_ASSETS:
        path = data_dir / url.lstrip('/')
        if path.exists():
            urls[url] = path
    return urls


def find_ap_started(lines: list[str]) -> tuple[str, int] | None:
    """Имя и канал точки портала из лога устройства."""
    for line in reversed(lines):
        m = RE_AP_STARTED.search(line)
        if m:
            return m.group(2), int(m.group(1))
    return None


def find_ap(lines: list[str]) -> str | None:
    """Имя точки доступа портала из лога устройства."""
    поднялась = find_ap_started(lines)
    return поднялась[0] if поднялась else None


def device_ap_name(stand: Any) -> str:
    """
    Имя точки портала по последней посылке, без скана эфира.

    `utils.cpp`, get_device_name: `<бренд>-<esp_id>`, дальше версия ЕСП.
    """
    посылка = stand.last_payload or {}
    esp_id, version = посылка.get('esp_id'), посылка.get('version_esp')
    return f'{BRAND_NAME}-{esp_id}-{version}' if esp_id and version else ''


def ap_in_air(board: AtBoard, ssid: str, timeout: float = 15.0):
    """
    Точка портала глазами AT-платы: скан по имени, не входя в неё.

    Свидетель, независимый от лога: лог приезжает с программатора, скан - с AT-платы.
    """
    deadline = time.monotonic() + timeout
    while True:
        try:
            for net in board.scan(ssid, timeout=min(20.0, timeout)):
                if net.ssid == ssid:
                    return net
        except AtError as err:
            logger.warning(f'скан эфира не вышел: {err}')
        if time.monotonic() >= deadline:
            return None
        time.sleep(1.0)


# Сколько ждать точку доступа после нажатия. От нажатия до строки
# `AP started` проходит секунд пять: attiny подаёт питание, ЕСП грузится и
# поднимает точку. Пятнадцати хватает с запасом, а больше ждать бессмысленно -
# если за это время точки нет, нажатие до attiny не дошло, и ждать надо не
# дольше, а заново.
AP_WAIT_S = 15.0

# Сколько всего пытаться. Нажатие не доходит, пока ЕСП запитана, а сеанс без
# сети живёт до двух минут (WAIT_ESP_MSEC): столько и терпим, нажимая заново.
PRESS_BUDGET_S = 150.0


def wait_ap(stand: Any, timeout: float) -> str | None:
    """Имя точки портала из лога, как только она поднялась; None - не поднялась."""
    deadline = time.monotonic() + timeout
    while True:
        stand.log.poll()
        ssid = find_ap(stand.log.lines)
        if ssid or time.monotonic() >= deadline:
            return ssid
        time.sleep(0.5)


# Сколько искать точку устройства в эфире, прежде чем решить, что его там нет.
# Скан по имени идёт по всем каналам и занимает секунды.
AIR_LOOK_S = 10.0


def rescue_stray_portal(cfg: Any, stand: Any,
                        board: AtBoard | None = None) -> tuple[bool, str]:
    """
    Вернуть в сеть стенда устройство, чей портал стенд не заметил.

    Строку о запуске точки можно потерять вместе с окном лога, а устройство при
    этом сидит в настройках до сторожевого таймера - десять минут. Всё это
    время кнопка его не будит: ЕСП запитана, и нажатие до attiny не доходит.

    Одного `/api/turnoff` мало. После заводского сброса устройство выходит из
    настроек без сети и приёмника, и 28 сентября такой выход стоил прогону
    сорока семи ошибок подряд: двадцать минут каждый тест падал на пустом
    приёмнике. Поэтому сперва сеть и приёмник, и только потом выход.
    """
    ssid = device_ap_name(stand)
    if not ssid:
        return False, ''
    своя = board is None
    board = board or AtBoard(cfg.atboard_port)
    try:
        if not ap_in_air(board, ssid, timeout=AIR_LOOK_S):
            return False, f'. Точки {ssid} в эфире нет: устройство не в настройках'
        board.join(ssid, timeout=20.0)
        configure(board, stand.ap_ssid, cfg.dut_password, cfg.http_url)
    except Exception as err:
        return False, (f'. Точка {ssid} в эфире есть, но вернуть устройство в '
                       f'сеть стенда не вышло: {type(err).__name__}: {err}')
    finally:
        if своя:
            board.close()
    return True, (f'. Точка {ssid} в эфире всё-таки была - стенд её не заметил; '
                  f'устройство возвращено в сеть стенда и выведено из настроек')


def open_portal(cfg: Any, stand: Any, timeout: float = PRESS_BUDGET_S) -> AtBoard:
    """
    Ватериус в режиме настройки, AT-плата в его сети. Закрыть плату - дело
    вызывающего.

    Нажатие доходит до attiny, только когда ЕСП обесточена: если предыдущий
    тест ещё доигрывает сеанс, кнопка нажимается впустую. Поэтому короткое
    ожидание и новое нажатие, а не одно долгое: в обычном случае портал
    поднимается за те же пять секунд.
    """
    stand.log.clear()
    ssid = None
    deadline = time.monotonic() + timeout
    while not ssid and time.monotonic() < deadline:
        stand.dut.hold_button()
        ssid = wait_ap(stand, min(AP_WAIT_S, max(0.0, deadline - time.monotonic())))
    if not ssid:
        raise PortalError(
            f'точка доступа портала не поднялась за {timeout:.0f} с: '
            f'устройство не проснулось или не увидело кнопку'
            f'{rescue_stray_portal(cfg, stand)[1]}')
    logger.info(f'портал: {ssid}')

    device = AtBoard(cfg.atboard_port)
    logger.info(f'адрес AT-платы: {device.join(ssid)}')
    # Имя точки нужно тому, кто её переживёт: на шаге подключения к домашней
    # сети точка переезжает на канал роутера, и клиента надо возвращать
    device.portal_ssid = ssid
    return device


@contextmanager
def session(cfg: Any, stand: Any, timeout: float = PRESS_BUDGET_S) -> Iterator[AtBoard]:
    """
    Ватериус в режиме настройки, AT-плата в его сети.

    Выход - командой `/api/turnoff`, а не по таймауту: иначе следующий тест
    ждал бы десять минут сторожевого таймера портала. Пока устройство не
    уснуло, ЕСП запитана и нажатие кнопки до attiny не доходит, поэтому
    выходим только дождавшись сна.

    Тест, закрывший портал сам (`turnoff`), команду второй раз не получает:
    точки уже нет, и AT-плата полминуты ищет её впустую. Если он и сеанс после
    выхода дождался сам, устройство уже спит - ждать его сна нечего.
    """
    device = open_portal(cfg, stand, timeout)
    try:
        yield device
    finally:
        if device.closed_at is None:
            turnoff(device)
        device.close()
        if not stand.slept_since(device.closed_at):
            stand.wait_asleep()


def post_json(board: AtBoard, path: str, **params: Any) -> dict[str, Any]:
    """
    Форма портала: поля телом, как их шлёт страница. Ответ - JSON целиком, без
    проверки: ошибки полей тест сверяет сам, в отличие от `_save`.
    """
    answer = board.post(path, HOST, body=urlencode(params).encode())
    assert answer.status == 200, f'{path}: код {answer.status}'
    return json.loads(answer.text or '{}')


def get_json(board: AtBoard, path: str) -> Any:
    """GET к API портала, ответ - разобранный JSON."""
    answer = board.get(path, HOST)
    assert answer.status == 200, f'{path}: код {answer.status}'
    return json.loads(answer.text or '{}')


def unresolved(text: str) -> tuple[str, ...]:
    return tuple(dict.fromkeys(RE_PLACEHOLDER.findall(text)))


def _fetch(board: AtBoard, url: str, host: str) -> Response | str:
    try:
        return board.get(url, host)
    except AtError as err:
        return str(err)


def check_pages(board: AtBoard, host: str = HOST) -> list[Result]:
    results = []
    for url in PAGES:
        answer = _fetch(board, url, host)
        if isinstance(answer, str):
            results.append(Result(url, 0, 0, error=answer))
            continue
        results.append(Result(url, answer.status, len(answer.body),
                              placeholders=unresolved(answer.text),
                              body=answer.body))
    return results


def check_assets(board: AtBoard, data_dir: Path, host: str = HOST) -> list[Result]:
    results = []
    for url, path in asset_urls(data_dir).items():
        answer = _fetch(board, url, host)
        if isinstance(answer, str):
            results.append(Result(url, 0, 0, error=answer))
            continue
        want = path.read_bytes()
        same = (hashlib.sha256(want).digest()
                == hashlib.sha256(answer.body).digest())
        results.append(Result(url, answer.status, len(answer.body),
                              expected=len(want), same=same, body=answer.body))
    return results


def check_api(board: AtBoard, host: str = HOST) -> list[Result]:
    results = []
    for url in API_URLS:
        answer = _fetch(board, url, host)
        if isinstance(answer, str):
            results.append(Result(url, 0, 0, error=answer))
            continue
        results.append(Result(url, answer.status, len(answer.body),
                              body=answer.body))
    return results


if __name__ == '__main__':
    import argparse
    import sys
    import time

    from loguru import logger

    from .config import load
    from .dut import Dut
    from .logwatch import LogWatcher
    from .programmer import find_port

    parser = argparse.ArgumentParser(description='обход портала через AT-плату')
    parser.add_argument('--port', default='/dev/cu.usbserial-0001',
                        help='последовательный порт AT-платы')
    parser.add_argument('--ssid', help='имя точки портала; по умолчанию - из лога')
    parser.add_argument('--press', action='store_true',
                        help='сначала ввести устройство в режим настройки кнопкой')
    parser.add_argument('--data', default=None, help='каталог образа ESP8266/data')
    parser.add_argument('--config', default=None, help='путь к stand.ini')
    args = parser.parse_args()

    cfg = load(args.config, search=True)
    data_dir = Path(args.data) if args.data else \
        Path(__file__).resolve().parents[2] / 'ESP8266' / 'data'

    ssid = args.ssid
    if args.press or not ssid:
        api = find_port(cfg.programmer_port)
        api.power_on()
        api.log_begin()
        dut = Dut(api)
        log = LogWatcher(api)
        if args.press:
            dut.init()
            log.clear()
            logger.info('удерживаю кнопку - режим настройки')
            dut.hold_button()
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline and not ssid:
            log.poll()
            ssid = find_ap(log.lines)
            if not ssid:
                time.sleep(1)
        if not ssid:
            logger.error('точка портала не поднялась')
            sys.exit(1)
    logger.info(f'точка портала: {ssid}')

    board = AtBoard(args.port)
    logger.info(f'адрес платы: {board.join(ssid)}')

    results = check_pages(board) + check_assets(board, data_dir) + check_api(board)
    bad = 0
    for r in results:
        mark = 'ok ' if r.ok else 'ПЛОХО'
        note = ''
        if r.expected is not None:
            note = f' образ {r.expected}' + ('' if r.same else ' РАЗОШЁЛСЯ')
        if r.placeholders:
            note += ' плейсхолдеры: ' + ','.join(r.placeholders)
        if r.error:
            note += ' ' + r.error
        bad += not r.ok
        print(f'{mark:5} {r.url:40} {r.status} {r.size:>6}{note}')
    print(f'\nвсего {len(results)}, плохих {bad}')
