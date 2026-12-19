"""Unit tests for the standalone Linux 5 GHz Wi-Fi hotspot launcher (fully mocked)."""

from __future__ import annotations

import shutil
import subprocess
import sys
import time
from typing import Any

import pytest

import hotspot_launcher as hl


class _FakePopen:
    """Mock subprocess.Popen instance tracking lifecycle calls."""

    def __init__(
        self,
        cmd: list[str],
        env: dict[str, str] | None = None,
        start_new_session: bool = False,
        *,
        wait_side_effect: Any = 0,
        poll_value: int | None = None,
    ) -> None:
        self.cmd = cmd
        self.env = env or {}
        self.start_new_session = start_new_session
        self._wait_side_effect = wait_side_effect
        self._poll_value = poll_value
        self.terminated = False
        self.killed = False
        self.wait_calls = 0

    def poll(self) -> int | None:
        return self._poll_value

    def terminate(self) -> None:
        self.terminated = True
        self._poll_value = -15

    def kill(self) -> None:
        self.killed = True
        self._poll_value = -9

    def wait(self, timeout: float | None = None) -> int:
        self.wait_calls += 1
        if self.terminated or self.killed:
            return self._poll_value if self._poll_value is not None else 0
        if isinstance(self._wait_side_effect, BaseException):
            raise self._wait_side_effect
        if callable(self._wait_side_effect):
            return self._wait_side_effect(timeout)
        self._poll_value = int(self._wait_side_effect)
        return self._poll_value


def _cp(args: list[str], returncode: int = 0, stdout: str = "", stderr: str = "") -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(args=args, returncode=returncode, stdout=stdout, stderr=stderr)


def _mock_bins_present(monkeypatch: pytest.MonkeyPatch) -> None:
    def fake_which(name: str, path: str | None = None) -> str | None:
        if name == "nmcli":
            return "/usr/bin/nmcli"
        if name == "dnsmasq":
            return "/usr/bin/dnsmasq"
        return None

    monkeypatch.setattr(shutil, "which", fake_which)


def test_missing_dnsmasq_exits_cleanly_without_calling_nmcli(
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    calls: list[list[str]] = []

    def fake_which(name: str, path: str | None = None) -> str | None:
        return "/usr/bin/nmcli" if name == "nmcli" else None

    def fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        calls.append(cmd)
        return _cp(cmd)

    monkeypatch.setattr(shutil, "which", fake_which)
    monkeypatch.setattr(subprocess, "run", fake_run)

    rc = hl.main([])
    captured = capsys.readouterr()
    assert rc == 1
    assert "dnsmasq" in captured.err
    assert "sudo pacman -S dnsmasq" in captured.err
    assert calls == []


def test_missing_nmcli_exits_cleanly(
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    monkeypatch.setattr(shutil, "which", lambda name, path=None: None)
    rc = hl.main([])
    captured = capsys.readouterr()
    assert rc == 1
    assert "nmcli" in captured.err


def test_detect_wifi_interface_priority_and_filters(monkeypatch: pytest.MonkeyPatch) -> None:
    status_output = "\n".join(
        [
            "lo:loopback:connected (externally)",
            "enp3s0:ethernet:connected",
            "p2p-dev-wlan0:wifi-p2p:disconnected",
            "wlan_old:wifi:unavailable",
            "wlan1:wifi:disconnected",
            "wlan0:wifi:connected",
        ]
    )
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda cmd, **kwargs: _cp(cmd, stdout=status_output),
    )
    assert hl.detect_wifi_interface() == "wlan0"

    disconnected_only = "\n".join(
        [
            "p2p-dev-wlan0:wifi-p2p:disconnected",
            "wlan1:wifi:disconnected",
        ]
    )
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda cmd, **kwargs: _cp(cmd, stdout=disconnected_only),
    )
    assert hl.detect_wifi_interface() == "wlan1"

    no_wifi = "enp3s0:ethernet:connected\nwlan0:wifi:unavailable\n"
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda cmd, **kwargs: _cp(cmd, stdout=no_wifi),
    )
    with pytest.raises(hl.LauncherError, match="No usable Wi-Fi interface"):
        hl.detect_wifi_interface()


def test_get_active_wifi_connection_unescapes_and_ignores_hotspot(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    active_out = "\n".join(
        [
            "uuid-eth:Wired:802-3-ethernet:enp3s0",
            "uuid-home:Home\\:5G\\\\Studio:802-11-wireless:wlan0",
        ]
    )
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda cmd, **kwargs: _cp(cmd, stdout=active_out),
    )
    conn = hl.get_active_wifi_connection("wlan0")
    assert conn == hl.ActiveConnection(uuid="uuid-home", name="Home:5G\\Studio")

    hotspot_only = "uuid-ap:syncmetro-ap:802-11-wireless:wlan0\n"
    monkeypatch.setattr(
        subprocess,
        "run",
        lambda cmd, **kwargs: _cp(cmd, stdout=hotspot_only),
    )
    assert hl.get_active_wifi_connection("wlan0") is None


def test_profile_creation_channel_fallback_and_uvicorn_launch(
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    _mock_bins_present(monkeypatch)
    nmcli_calls: list[list[str]] = []
    launched: list[_FakePopen] = []
    up_attempts = 0
    ip_polls = 0

    def fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        nonlocal up_attempts, ip_polls
        nmcli_calls.append(cmd)
        if cmd[1:] == ["-t", "-f", "DEVICE,TYPE,STATE", "device", "status"]:
            return _cp(cmd, stdout="wlan0:wifi:connected\n")
        if cmd[1:] == ["-t", "-f", "UUID,NAME,TYPE,DEVICE", "connection", "show", "--active"]:
            return _cp(cmd, stdout="prev-uuid-123:RehearsalWifi:802-11-wireless:wlan0\n")
        if cmd[1:] == ["connection", "show", "id", hl.PROFILE_NAME]:
            return _cp(cmd, returncode=10, stderr="not found")
        if cmd[1:3] == ["connection", "add"]:
            return _cp(cmd)
        if cmd[1:3] == ["connection", "modify"]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", hl.PROFILE_NAME]:
            up_attempts += 1
            if up_attempts == 1:
                return _cp(cmd, returncode=4, stderr="channel 36 unavailable")
            if up_attempts == 2:
                return _cp(cmd, returncode=4, stderr="channel 149 unavailable")
            return _cp(cmd, returncode=0)
        if cmd[1:] == ["-g", "IP4.ADDRESS", "device", "show", "wlan0"]:
            ip_polls += 1
            if ip_polls == 1:
                return _cp(cmd, stdout="")
            if ip_polls == 2:
                return _cp(cmd, stdout="169.254.1.5/16\n")
            return _cp(cmd, stdout="10.42.0.1/24\n")
        if cmd[1:] == ["connection", "down", hl.PROFILE_NAME]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", "prev-uuid-123"]:
            return _cp(cmd)
        raise AssertionError(f"Unexpected nmcli call: {cmd}")

    def fake_popen(cmd: list[str], env: dict[str, str] | None = None, **kwargs: Any) -> _FakePopen:
        proc = _FakePopen(
            cmd,
            env=env,
            start_new_session=kwargs.get("start_new_session", False),
            wait_side_effect=KeyboardInterrupt(),
        )
        launched.append(proc)
        return proc

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.setattr(subprocess, "Popen", fake_popen)
    monkeypatch.setattr(time, "sleep", lambda _s: None)

    rc = hl.main([])
    captured = capsys.readouterr()

    assert rc == 0
    assert up_attempts == 3

    add_call = next(c for c in nmcli_calls if c[1:3] == ["connection", "add"])
    assert "autoconnect" in add_call and "no" in add_call
    assert hl.PROFILE_NAME in add_call

    mod_calls = [c for c in nmcli_calls if c[1:3] == ["connection", "modify"]]
    first_mod = mod_calls[0]
    assert "connection.autoconnect" in first_mod and "no" in first_mod
    assert "802-11-wireless.mode" in first_mod and "ap" in first_mod
    assert "802-11-wireless.band" in first_mod and "a" in first_mod
    assert "802-11-wireless.channel" in first_mod and "36" in first_mod
    assert "wifi-sec.key-mgmt" in first_mod and "wpa-psk" in first_mod
    assert "wifi-sec.psk" in first_mod and hl.DEFAULT_PASSWORD in first_mod
    assert "ipv4.method" in first_mod and "shared" in first_mod
    assert "ipv6.method" in first_mod and "ignore" in first_mod
    assert mod_calls[1][-2:] == ["802-11-wireless.channel", "149"]
    assert mod_calls[2][-2:] == ["802-11-wireless.channel", "0"]

    assert len(launched) == 1
    proc = launched[0]
    assert proc.cmd == [sys.executable, "-m", "uvicorn", "app.main:app", "--host", "0.0.0.0", "--port", "8000"]
    assert proc.env["ADVERTISE_HOST"] == "10.42.0.1"
    assert proc.env["PORT"] == "8000"
    assert proc.start_new_session is True
    assert proc.terminated is True

    assert "monotonic-5G" in captured.out
    assert "syncmetro1234" in captured.out
    assert "10.42.0.1" in captured.out
    assert "ws://10.42.0.1:8000/ws" in captured.out
    assert "5 GHz (a), auto" in captured.out
    assert "█" in captured.out
    assert "Press Ctrl+C to stop server and restore Wi-Fi." in captured.out

    assert ["nmcli", "connection", "down", hl.PROFILE_NAME] in nmcli_calls
    assert ["nmcli", "connection", "up", "prev-uuid-123"] in nmcli_calls


def test_existing_profile_skips_add_and_respects_band_bg_and_explicit_channel(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    calls: list[list[str]] = []

    def fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        calls.append(cmd)
        return _cp(cmd, returncode=0)

    monkeypatch.setattr(subprocess, "run", fake_run)

    active_ch = hl.activate_hotspot("wlan0", "BandNet", "secret1234", "bg", None)
    assert active_ch is None
    assert not any(c[1:3] == ["connection", "add"] for c in calls)
    mod_call = next(c for c in calls if c[1:3] == ["connection", "modify"])
    assert mod_call[mod_call.index("802-11-wireless.band") + 1] == "bg"
    assert mod_call[mod_call.index("802-11-wireless.channel") + 1] == "0"

    calls.clear()
    explicit_ch = hl.activate_hotspot("wlan0", "BandNet", "secret1234", "a", 44)
    assert explicit_ch == 44
    mod_call = next(c for c in calls if c[1:3] == ["connection", "modify"])
    assert mod_call[mod_call.index("802-11-wireless.channel") + 1] == "44"


def test_all_5ghz_attempts_fail_prints_error_and_restores_wifi(
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    _mock_bins_present(monkeypatch)
    nmcli_calls: list[list[str]] = []
    popen_called = False

    def fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        nmcli_calls.append(cmd)
        if cmd[1:] == ["-t", "-f", "DEVICE,TYPE,STATE", "device", "status"]:
            return _cp(cmd, stdout="wlan0:wifi:connected\n")
        if cmd[1:] == ["-t", "-f", "UUID,NAME,TYPE,DEVICE", "connection", "show", "--active"]:
            return _cp(cmd, stdout="prev-uuid:HomeWifi:802-11-wireless:wlan0\n")
        if cmd[1:] == ["connection", "show", "id", hl.PROFILE_NAME]:
            return _cp(cmd, returncode=0)
        if cmd[1:3] == ["connection", "modify"]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", hl.PROFILE_NAME]:
            return _cp(cmd, returncode=4, stderr="Error: AP mode not allowed on 5GHz (NO-IR)")
        if cmd[1:] == ["connection", "down", hl.PROFILE_NAME]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", "prev-uuid"]:
            return _cp(cmd)
        raise AssertionError(f"Unexpected nmcli call: {cmd}")

    def fake_popen(*args: Any, **kwargs: Any) -> _FakePopen:
        nonlocal popen_called
        popen_called = True
        return _FakePopen(["uvicorn"])

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.setattr(subprocess, "Popen", fake_popen)

    rc = hl.main([])
    captured = capsys.readouterr()

    assert rc == 1
    assert popen_called is False
    assert "NO-IR" in captured.err
    assert "iw reg get" in captured.err
    assert "--band bg" in captured.err
    assert ["nmcli", "connection", "down", hl.PROFILE_NAME] in nmcli_calls
    assert ["nmcli", "connection", "up", "prev-uuid"] in nmcli_calls


def test_teardown_without_previous_wifi_only_brings_hotspot_down(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    _mock_bins_present(monkeypatch)
    nmcli_calls: list[list[str]] = []

    def fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        nmcli_calls.append(cmd)
        if cmd[1:] == ["-t", "-f", "DEVICE,TYPE,STATE", "device", "status"]:
            return _cp(cmd, stdout="wlan0:wifi:disconnected\n")
        if cmd[1:] == ["-t", "-f", "UUID,NAME,TYPE,DEVICE", "connection", "show", "--active"]:
            return _cp(cmd, stdout="")
        if cmd[1:] == ["connection", "show", "id", hl.PROFILE_NAME]:
            return _cp(cmd, returncode=0)
        if cmd[1:3] == ["connection", "modify"]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", hl.PROFILE_NAME]:
            return _cp(cmd)
        if cmd[1:] == ["-g", "IP4.ADDRESS", "device", "show", "wlan0"]:
            return _cp(cmd, stdout="10.42.0.1/24\n")
        if cmd[1:] == ["connection", "down", hl.PROFILE_NAME]:
            return _cp(cmd)
        raise AssertionError(f"Unexpected nmcli call: {cmd}")

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.setattr(
        subprocess,
        "Popen",
        lambda cmd, env=None, **kwargs: _FakePopen(cmd, env=env, wait_side_effect=KeyboardInterrupt()),
    )

    rc = hl.main([])
    assert rc == 0
    assert ["nmcli", "connection", "down", hl.PROFILE_NAME] in nmcli_calls
    up_calls = [c for c in nmcli_calls if c[1:3] == ["connection", "up"]]
    assert up_calls == [["nmcli", "connection", "up", hl.PROFILE_NAME]]


def test_gateway_timeout_and_nonzero_uvicorn_exit_still_teardown(
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    _mock_bins_present(monkeypatch)
    nmcli_calls: list[list[str]] = []
    now = 0.0

    def fake_monotonic() -> float:
        return now

    def fake_sleep(seconds: float) -> None:
        nonlocal now
        now += seconds if seconds > 0 else 1.0

    def fake_run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        nmcli_calls.append(cmd)
        if cmd[1:] == ["-t", "-f", "DEVICE,TYPE,STATE", "device", "status"]:
            return _cp(cmd, stdout="wlan0:wifi:connected\n")
        if cmd[1:] == ["-t", "-f", "UUID,NAME,TYPE,DEVICE", "connection", "show", "--active"]:
            return _cp(cmd, stdout="prev-uuid:Studio:802-11-wireless:wlan0\n")
        if cmd[1:] == ["connection", "show", "id", hl.PROFILE_NAME]:
            return _cp(cmd, returncode=0)
        if cmd[1:3] == ["connection", "modify"]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", hl.PROFILE_NAME]:
            return _cp(cmd)
        if cmd[1:] == ["-g", "IP4.ADDRESS", "device", "show", "wlan0"]:
            return _cp(cmd, stdout="")
        if cmd[1:] == ["connection", "down", hl.PROFILE_NAME]:
            return _cp(cmd)
        if cmd[1:] == ["connection", "up", "prev-uuid"]:
            return _cp(cmd)
        raise AssertionError(f"Unexpected nmcli call: {cmd}")

    monkeypatch.setattr(subprocess, "run", fake_run)
    monkeypatch.setattr(time, "monotonic", fake_monotonic)
    monkeypatch.setattr(time, "sleep", fake_sleep)

    rc = hl.main([])
    assert rc == 1
    assert "Timed out" in capsys.readouterr().err
    assert ["nmcli", "connection", "down", hl.PROFILE_NAME] in nmcli_calls
    assert ["nmcli", "connection", "up", "prev-uuid"] in nmcli_calls

    nmcli_calls.clear()

    def fake_run_with_ip(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        nmcli_calls.append(cmd)
        if cmd[1:] == ["-g", "IP4.ADDRESS", "device", "show", "wlan0"]:
            return _cp(cmd, stdout="10.42.0.1/24\n")
        return fake_run(cmd, **kwargs)

    monkeypatch.setattr(subprocess, "run", fake_run_with_ip)
    monkeypatch.setattr(
        subprocess,
        "Popen",
        lambda cmd, env=None, **kwargs: _FakePopen(cmd, env=env, wait_side_effect=3),
    )
    rc2 = hl.main(["--no-qr"])
    assert rc2 == 3
    assert ["nmcli", "connection", "down", hl.PROFILE_NAME] in nmcli_calls
    assert ["nmcli", "connection", "up", "prev-uuid"] in nmcli_calls


def test_no_hotspot_skips_nmcli_and_preserves_env(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(shutil, "which", lambda name, path=None: None)
    calls: list[list[str]] = []
    launched: list[_FakePopen] = []

    monkeypatch.setattr(subprocess, "run", lambda cmd, **kwargs: calls.append(cmd) or _cp(cmd))

    def fake_popen(cmd: list[str], env: dict[str, str] | None = None, **kwargs: Any) -> _FakePopen:
        proc = _FakePopen(cmd, env=env, wait_side_effect=0)
        launched.append(proc)
        return proc

    monkeypatch.setattr(subprocess, "Popen", fake_popen)

    cfg = hl.parse_args(["--no-hotspot", "--port", "6969"], env={"CUSTOM_VAR": "1"})
    rc = hl.run_launcher(cfg, base_env={"CUSTOM_VAR": "1"})
    assert rc == 0
    assert calls == []
    assert len(launched) == 1
    assert launched[0].cmd[-2:] == ["--port", "6969"]
    assert launched[0].env["PORT"] == "6969"
    assert "ADVERTISE_HOST" not in launched[0].env


def test_env_defaults_cli_precedence_and_validation() -> None:
    env = {
        "HOTSPOT_SSID": "env-ssid",
        "HOTSPOT_PASSWORD": "env-password",
        "PORT": "7070",
    }
    cfg = hl.parse_args([], env=env)
    assert cfg.ssid == "env-ssid"
    assert cfg.password == "env-password"
    assert cfg.port == 7070

    cfg_override = hl.parse_args(
        ["--ssid", "cli-ssid", "--password", "cli-password", "--port", "6969", "--band", "bg"],
        env=env,
    )
    assert cfg_override.ssid == "cli-ssid"
    assert cfg_override.password == "cli-password"
    assert cfg_override.port == 6969
    assert cfg_override.band == "bg"

    with pytest.raises(hl.LauncherError, match="8 to 63"):
        hl.parse_args(["--password", "short"], env={})

    with pytest.raises(hl.LauncherError, match="Invalid port"):
        hl.parse_args(["--port", "70000"], env={})


def _verify_qr_structure(matrix: list[list[bool]]) -> None:
    size = len(matrix)
    assert size in (21, 25, 29, 33, 37, 41)
    assert all(len(row) == size for row in matrix)

    def check_finder(top: int, left: int) -> None:
        for dr in range(7):
            for dc in range(7):
                expected = dr in (0, 6) or dc in (0, 6) or (2 <= dr <= 4 and 2 <= dc <= 4)
                assert matrix[top + dr][left + dc] is expected

    check_finder(0, 0)
    check_finder(0, size - 7)
    check_finder(size - 7, 0)

    for i in range(8, size - 8):
        assert matrix[6][i] is (i % 2 == 0)
        assert matrix[i][6] is (i % 2 == 0)

    assert matrix[size - 8][8] is True

    copy1 = [
        (8, 0), (8, 1), (8, 2), (8, 3), (8, 4), (8, 5), (8, 7), (8, 8),
        (7, 8), (5, 8), (4, 8), (3, 8), (2, 8), (1, 8), (0, 8),
    ]
    copy2 = [
        (size - 1, 8), (size - 2, 8), (size - 3, 8), (size - 4, 8),
        (size - 5, 8), (size - 6, 8), (size - 7, 8),
        (8, size - 8), (8, size - 7), (8, size - 6), (8, size - 5),
        (8, size - 4), (8, size - 3), (8, size - 2), (8, size - 1),
    ]
    v1 = sum((1 << (14 - i)) for i, (r, c) in enumerate(copy1) if matrix[r][c])
    v2 = sum((1 << (14 - i)) for i, (r, c) in enumerate(copy2) if matrix[r][c])
    assert v1 == v2

    # Verify BCH(15,5) syndrome == 0 after unmasking with 0x5412
    rem = v1 ^ 0x5412
    for bit_pos in range(14, 9, -1):
        if rem & (1 << bit_pos):
            rem ^= 0x537 << (bit_pos - 10)
    assert rem == 0


def test_wifi_qr_payload_and_matrix_versions() -> None:
    assert hl.format_wifi_qr_payload("monotonic-5G", "syncmetro1234") == (
        "WIFI:T:WPA;S:monotonic-5G;P:syncmetro1234;;"
    )
    assert hl.format_wifi_qr_payload('a\\b;c,d"e:f', "p;w:1") == (
        r'WIFI:T:WPA;S:a\\b\;c\,d\"e\:f;P:p\;w\:1;;'
    )

    for payload in (
        "SHORT-V1",
        "WIFI:T:WPA;S:monotonic-5G;P:syncmetro1234;;",
        "V6-" + "A" * 115,
    ):
        matrix = hl.encode_qr_matrix(payload)
        assert matrix is not None
        _verify_qr_structure(matrix)

    assert hl.encode_qr_matrix("X" * 140) is None
    rendered = hl.render_qr_terminal("WIFI:T:WPA;S:monotonic-5G;P:syncmetro1234;;")
    assert rendered is not None
    assert "█" in rendered
    assert "\x1b[" not in rendered
    rendered_ansi = hl.render_qr_terminal("WIFI:T:WPA;S:monotonic-5G;P:syncmetro1234;;", ansi=True)
    assert rendered_ansi is not None
    assert "\x1b[40;37;1m" in rendered_ansi
