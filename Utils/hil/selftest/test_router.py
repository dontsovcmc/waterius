"""
Консоль роутера по SSH - без железа: клиент paramiko подменён.

Цена вопроса известна по прогону 20.09: консоль WT32-ETH01 закрыла соединение на
середине многочасового набора, и дальше каждая команда падала - ни один из оставшейся
сотни тестов до прошивки не дошёл. Здесь проверяется, что обрыв переживается, обрыв на
середине ответа называется своим именем, а ключ хоста сверяется.
"""

from __future__ import annotations

from typing import Any

import paramiko
import pytest

from ..router import RouterError, SshTransport

KEY = 'SHA256:8doTdx+7W6nTt2WSld7oC9ZSgQTeJWRawgRl6/Ye5fY'


class Key:
    def __init__(self, fingerprint: str) -> None:
        self.fingerprint = fingerprint


class Stream:
    def __init__(self, data: bytes, broken: bool = False) -> None:
        self._data = data
        self._broken = broken

    def read(self) -> bytes:
        if self._broken:
            raise paramiko.SSHException('channel closed')
        return self._data


class Router:
    """Роутер за подменённым клиентом: ключ, пароль и поломки задаёт тест."""

    def __init__(self, key: str = KEY, password: str = 'secret') -> None:
        self.key = key
        self.password = password
        self.connections = 0
        self.closed = 0
        self.commands: list[str] = []
        self.refuse_channel = 0         # столько раз не открыть канал
        self.break_answer = 0           # столько раз оборвать после отправки команды

    def client(self) -> Any:
        router = self

        class Channel:
            def __init__(self) -> None:
                self.line = ''
                self.broken = False

            def settimeout(self, timeout: float) -> None:
                pass

            def exec_command(self, line: str) -> None:
                router.commands.append(line)
                self.line = line
                if router.break_answer:
                    router.break_answer -= 1
                    self.broken = True

            def makefile(self, mode: str) -> Stream:
                return Stream(f'ответ на {self.line}\n'.encode(), broken=self.broken)

            def makefile_stderr(self, mode: str) -> Stream:
                return Stream(b'')

            def close(self) -> None:
                pass

        class Transport:
            def set_keepalive(self, interval: int) -> None:
                pass

            def is_active(self) -> bool:
                return True

            def open_session(self, timeout: float) -> Channel:
                if router.refuse_channel:
                    router.refuse_channel -= 1
                    raise paramiko.SSHException('unable to open channel')
                return Channel()

        class Client:
            def set_missing_host_key_policy(self, policy: Any) -> None:
                self.policy = policy

            def connect(self, host: str, **kwargs: Any) -> None:
                self.policy.missing_host_key(self, host, Key(router.key))
                if kwargs['password'] != router.password:
                    raise paramiko.AuthenticationException('denied')
                router.connections += 1

            def get_transport(self) -> Transport:
                return Transport()

            def close(self) -> None:
                router.closed += 1

        return Client()


def ssh(router: Router, host_key: str = KEY, pinned: list[str] | None = None) -> SshTransport:
    return SshTransport('192.168.1.240', 'secret', host_key,
                        pin_key=None if pinned is None else pinned.append,
                        client=router.client)


def test_команда_после_обрыва_уходит_на_поднятой_заново_консоли() -> None:
    router = Router()
    transport = ssh(router)
    router.refuse_channel = 1

    assert transport.run('show config', 4.0) == 'ответ на show config\n'
    assert router.connections == 2, 'консоль не поднималась заново'
    assert router.commands == ['show config'], 'команда ушла дважды'


def test_обрыв_после_отправки_команду_не_повторяет() -> None:
    """Роутер мог выполнить команду: второе `acl … deny` - это второе правило."""
    router = Router()
    transport = ssh(router)
    router.break_answer = 1

    with pytest.raises(RouterError, match='повторять её стенд не вправе'):
        transport.run('acl to_ap TCP 192.168.4.100 * any 80 deny', 4.0)
    assert router.commands == ['acl to_ap TCP 192.168.4.100 * any 80 deny']
    assert transport.run('show acl', 4.0) == 'ответ на show acl\n'
    assert router.connections == 2, 'после обрыва консоль поднимается заново'


def test_первый_вход_записывает_ключ() -> None:
    pinned: list[str] = []

    transport = ssh(Router(), host_key='', pinned=pinned)

    assert pinned == [KEY]
    assert transport.host_key == KEY


def test_чужой_ключ_останавливает_подъём() -> None:
    with pytest.raises(RouterError, match='ключ хоста SHA256:чужой.*записан SHA256:8doT'):
        ssh(Router(key='SHA256:чужой'))


def test_неверный_пароль_не_ждёт_минуту_и_закрывает_сессию() -> None:
    """Роутер пускает одну сессию: брошенная после отказа заняла бы её."""
    router = Router()
    with pytest.raises(RouterError, match='пароль консоли не подошёл'):
        SshTransport('192.168.1.240', 'не тот', KEY, client=router.client)
    assert router.closed == 1
