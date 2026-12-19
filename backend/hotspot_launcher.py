"""Standalone Linux 5 GHz Wi-Fi hotspot CLI launcher for the Monotonic sync server."""

from __future__ import annotations

import argparse
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
import ipaddress
import os
import shutil
import signal
import subprocess
import sys
import threading
import time
from typing import Any

PROFILE_NAME = "syncmetro-ap"
DEFAULT_SSID = "monotonic-5G"
DEFAULT_PASSWORD = "monotonic"
DEFAULT_PORT = 8000
DEFAULT_BAND = "a"
DEFAULT_5GHZ_CHANNELS: tuple[int | None, ...] = (36, 149, None)
UVICORN_APP_TARGET = "app.main:app"
GATEWAY_POLL_TIMEOUT_S = 10.0
GATEWAY_POLL_INTERVAL_S = 0.25
UVICORN_SHUTDOWN_TIMEOUT_S = 5.0

# ISO/IEC 18004 Model 2 parameters for Byte mode, ECC Level L, Versions 1-6:
# (version, size, total_data_codewords, ec_codewords_per_block, num_blocks, align_center)
_QR_VERSIONS: tuple[tuple[int, int, int, int, int, int | None], ...] = (
    (1, 21, 19, 7, 1, None),
    (2, 25, 34, 10, 1, 18),
    (3, 29, 55, 15, 1, 22),
    (4, 33, 80, 20, 1, 26),
    (5, 37, 108, 26, 1, 30),
    (6, 41, 136, 18, 2, 34),
)

_QR_FINDER_LIKE_A = (True, False, True, True, True, False, True, False, False, False, False)
_QR_FINDER_LIKE_B = (False, False, False, False, True, False, True, True, True, False, True)


class LauncherError(RuntimeError):
    """User-facing launcher error printed cleanly without a traceback."""


class _ShutdownSignal(BaseException):
    """Internal signal exception so finally blocks always run teardown."""


@dataclass(frozen=True)
class ActiveConnection:
    """Represents a previously active NetworkManager Wi-Fi connection."""

    uuid: str
    name: str


@dataclass(frozen=True)
class HotspotConfig:
    """Parsed CLI and environment configuration for the launcher."""

    ssid: str
    password: str
    port: int
    band: str
    channel: int | None
    iface: str | None
    no_hotspot: bool
    no_qr: bool


@dataclass(frozen=True)
class ActiveHotspot:
    """Resolved runtime metadata for an active hotspot session."""

    iface: str
    profile_name: str
    ssid: str
    password: str
    band: str
    channel: int | None
    gateway_ip: str


def _parse_port(raw: str, *, source: str) -> int:
    stripped = raw.strip()
    try:
        port = int(stripped)
    except ValueError as exc:
        raise LauncherError(f"Invalid port from {source}: {raw!r} (expected integer 1-65535).") from exc
    if not (1 <= port <= 65535):
        raise LauncherError(f"Invalid port from {source}: {port} (expected integer 1-65535).")
    return port


def build_arg_parser(env: Mapping[str, str] | None = None) -> argparse.ArgumentParser:
    """Build the CLI argument parser with environment-variable defaults."""
    active_env = os.environ if env is None else env
    default_ssid = active_env.get("HOTSPOT_SSID") or DEFAULT_SSID
    default_password = active_env.get("HOTSPOT_PASSWORD") or DEFAULT_PASSWORD
    default_port_raw = active_env.get("PORT") or str(DEFAULT_PORT)

    parser = argparse.ArgumentParser(
        prog="host",
        description=(
            "Start a dedicated 5 GHz Wi-Fi hotspot via NetworkManager (nmcli), "
            "launch the Monotonic sync server, and restore previous Wi-Fi on exit."
        ),
    )
    parser.add_argument(
        "--ssid",
        default=default_ssid,
        help=f"Hotspot Wi-Fi SSID (env: HOTSPOT_SSID, default: {DEFAULT_SSID}).",
    )
    parser.add_argument(
        "--password",
        default=default_password,
        help=f"WPA2 hotspot password, min 8 chars (env: HOTSPOT_PASSWORD, default: {DEFAULT_PASSWORD}).",
    )
    parser.add_argument(
        "--port",
        default=default_port_raw,
        help=f"Uvicorn TCP port (env: PORT, default: {DEFAULT_PORT}).",
    )
    parser.add_argument(
        "--band",
        choices=("a", "bg"),
        default=DEFAULT_BAND,
        help="Wi-Fi band: 'a' for 5 GHz (default) or 'bg' for 2.4 GHz fallback.",
    )
    parser.add_argument(
        "--channel",
        type=int,
        default=None,
        help="Optional Wi-Fi channel override (default on 5 GHz tries 36, 149, then auto).",
    )
    parser.add_argument(
        "--iface",
        default=None,
        help="Optional Wi-Fi interface name override (auto-detected via nmcli if omitted).",
    )
    parser.add_argument(
        "--no-hotspot",
        action="store_true",
        help="Run Uvicorn normally without modifying NetworkManager or Wi-Fi.",
    )
    parser.add_argument(
        "--no-qr",
        action="store_true",
        help="Hide the ASCII Wi-Fi QR code in the startup banner.",
    )
    return parser


def parse_args(
    argv: Sequence[str] | None = None,
    env: Mapping[str, str] | None = None,
) -> HotspotConfig:
    """Parse and validate CLI arguments and environment defaults."""
    active_env = os.environ if env is None else env
    parser = build_arg_parser(env=active_env)
    args = parser.parse_args(argv)

    port_source = "--port" if args.port != (active_env.get("PORT") or str(DEFAULT_PORT)) else "PORT"
    port = _parse_port(str(args.port), source=port_source)

    if not args.no_hotspot:
        ssid_bytes = args.ssid.encode("utf-8")
        if not args.ssid or len(ssid_bytes) > 32:
            raise LauncherError(
                f"Invalid hotspot SSID {args.ssid!r}: must be 1-32 UTF-8 bytes."
            )
        if not (8 <= len(args.password) <= 63):
            raise LauncherError(
                "Invalid hotspot password: WPA2 requires 8 to 63 characters."
            )
        if args.channel is not None and args.channel < 1:
            raise LauncherError(f"Invalid Wi-Fi channel: {args.channel} (must be >= 1).")

    return HotspotConfig(
        ssid=args.ssid,
        password=args.password,
        port=port,
        band=args.band,
        channel=args.channel,
        iface=args.iface.strip() if isinstance(args.iface, str) and args.iface.strip() else None,
        no_hotspot=bool(args.no_hotspot),
        no_qr=bool(args.no_qr),
    )


def find_nmcli() -> str | None:
    """Locate the nmcli binary in PATH."""
    return shutil.which("nmcli")


def find_dnsmasq() -> str | None:
    """Locate dnsmasq in PATH or standard system binary directories."""
    return shutil.which("dnsmasq") or shutil.which("dnsmasq", path="/usr/bin:/usr/sbin:/sbin")


def check_prerequisites() -> None:
    """Verify nmcli and dnsmasq are available before touching NetworkManager."""
    if find_nmcli() is None:
        raise LauncherError(
            "NetworkManager 'nmcli' was not found in PATH. "
            "Install/enable NetworkManager or run with --no-hotspot."
        )
    if find_dnsmasq() is None:
        raise LauncherError(
            "Required dependency 'dnsmasq' was not found (NetworkManager ipv4.method=shared "
            "requires dnsmasq for DHCP). Install it first — e.g. Arch Linux: "
            "sudo pacman -S dnsmasq (Debian/Ubuntu: sudo apt install dnsmasq-base, "
            "Fedora: sudo dnf install dnsmasq)."
        )


def _split_nmcli_terse_line(line: str) -> list[str]:
    """Split an `nmcli -t` line on unescaped colons and unescape '\\:' / '\\\\'."""
    fields: list[str] = []
    current: list[str] = []
    i = 0
    length = len(line)
    while i < length:
        ch = line[i]
        if ch == "\\" and i + 1 < length:
            nxt = line[i + 1]
            if nxt in (":", "\\"):
                current.append(nxt)
                i += 2
                continue
        if ch == ":":
            fields.append("".join(current))
            current = []
        else:
            current.append(ch)
        i += 1
    fields.append("".join(current))
    return fields


def _run_nmcli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["nmcli", *args],
        capture_output=True,
        text=True,
        check=False,
    )


def _nmcli_error_text(proc: subprocess.CompletedProcess[str]) -> str:
    return (proc.stderr or proc.stdout or f"nmcli exited with code {proc.returncode}").strip()


def detect_wifi_interface() -> str:
    """Auto-detect an active (or usable) Wi-Fi interface via nmcli."""
    proc = _run_nmcli("-t", "-f", "DEVICE,TYPE,STATE", "device", "status")
    if proc.returncode != 0:
        raise LauncherError(f"Failed to query NetworkManager devices: {_nmcli_error_text(proc)}")

    connected: list[str] = []
    usable: list[str] = []
    for raw_line in proc.stdout.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        fields = _split_nmcli_terse_line(line)
        if len(fields) < 3:
            continue
        device, dev_type, state = fields[0].strip(), fields[1].strip(), fields[2].strip().lower()
        if not device or dev_type != "wifi":
            continue
        if state in ("unmanaged", "unavailable"):
            continue
        if state == "connected" or state.startswith("connected") or state.startswith("connecting"):
            connected.append(device)
        else:
            usable.append(device)

    if connected:
        return connected[0]
    if usable:
        return usable[0]
    raise LauncherError(
        "No usable Wi-Fi interface detected. Ensure Wi-Fi is enabled ('nmcli radio wifi on') "
        "or pass --iface <device>."
    )


def get_active_wifi_connection(
    iface: str,
    profile_name: str = PROFILE_NAME,
) -> ActiveConnection | None:
    """Return the currently active non-hotspot Wi-Fi connection on `iface`, if any."""
    proc = _run_nmcli("-t", "-f", "UUID,NAME,TYPE,DEVICE", "connection", "show", "--active")
    if proc.returncode != 0:
        return None

    for raw_line in proc.stdout.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        fields = _split_nmcli_terse_line(line)
        if len(fields) < 4:
            continue
        uuid, name, conn_type, device = (
            fields[0].strip(),
            fields[1].strip(),
            fields[2].strip().lower(),
            fields[3].strip(),
        )
        if device != iface:
            continue
        if conn_type not in ("802-11-wireless", "wifi"):
            continue
        if name == profile_name:
            continue
        if uuid or name:
            return ActiveConnection(uuid=uuid, name=name)
    return None


def channel_candidates_for(band: str, channel: int | None) -> tuple[int | None, ...]:
    """Return ordered channel attempts for hotspot activation."""
    if channel is not None:
        return (channel,)
    if band == "a":
        return DEFAULT_5GHZ_CHANNELS
    return (None,)


def profile_exists(profile_name: str = PROFILE_NAME) -> bool:
    """Return True if the named NetworkManager connection profile already exists."""
    proc = _run_nmcli("connection", "show", "id", profile_name)
    return proc.returncode == 0


def ensure_hotspot_profile(
    iface: str,
    ssid: str,
    password: str,
    band: str,
    channel: int | None,
    profile_name: str = PROFILE_NAME,
) -> None:
    """Create (if missing) and configure the reusable NetworkManager AP profile."""
    if not profile_exists(profile_name):
        add_proc = _run_nmcli(
            "connection",
            "add",
            "type",
            "wifi",
            "ifname",
            iface,
            "con-name",
            profile_name,
            "autoconnect",
            "no",
            "ssid",
            ssid,
        )
        if add_proc.returncode != 0:
            raise LauncherError(
                f"Failed to create NetworkManager profile '{profile_name}': "
                f"{_nmcli_error_text(add_proc)}"
            )

    channel_value = str(channel) if channel is not None else "0"
    mod_proc = _run_nmcli(
        "connection",
        "modify",
        profile_name,
        "connection.interface-name",
        iface,
        "connection.autoconnect",
        "no",
        "802-11-wireless.mode",
        "ap",
        "802-11-wireless.ssid",
        ssid,
        "802-11-wireless.band",
        band,
        "802-11-wireless.channel",
        channel_value,
        "wifi-sec.key-mgmt",
        "wpa-psk",
        "wifi-sec.psk",
        password,
        "ipv4.method",
        "shared",
        "ipv6.method",
        "ignore",
    )
    if mod_proc.returncode != 0:
        raise LauncherError(
            f"Failed to configure NetworkManager profile '{profile_name}': "
            f"{_nmcli_error_text(mod_proc)}"
        )


def activate_hotspot(
    iface: str,
    ssid: str,
    password: str,
    band: str,
    channel: int | None,
    profile_name: str = PROFILE_NAME,
) -> int | None:
    """Configure and bring up the hotspot, falling back across 5 GHz channels if needed."""
    candidates = channel_candidates_for(band, channel)
    attempts: list[tuple[int | None, str]] = []

    for index, candidate in enumerate(candidates):
        if index == 0:
            ensure_hotspot_profile(
                iface=iface,
                ssid=ssid,
                password=password,
                band=band,
                channel=candidate,
                profile_name=profile_name,
            )
        else:
            channel_value = str(candidate) if candidate is not None else "0"
            mod_proc = _run_nmcli(
                "connection",
                "modify",
                profile_name,
                "802-11-wireless.channel",
                channel_value,
            )
            if mod_proc.returncode != 0:
                raise LauncherError(
                    f"Failed to update hotspot channel on '{profile_name}': "
                    f"{_nmcli_error_text(mod_proc)}"
                )

        up_proc = _run_nmcli("connection", "up", profile_name)
        if up_proc.returncode == 0:
            return candidate

        attempts.append((candidate, _nmcli_error_text(up_proc)))

    details = "\n".join(
        f"  - band={band}, channel={'auto' if ch is None else ch}: {err}"
        for ch, err in attempts
    )
    hint = ""
    if band == "a":
        hint = (
            "\nHint: Your Wi-Fi driver or regulatory domain may disallow 5 GHz AP mode. "
            "Check 'iw reg get' (and 'iw list'), or retry with '--band bg' for 2.4 GHz fallback."
        )
    raise LauncherError(
        f"Failed to activate hotspot profile '{profile_name}' on {iface}:\n{details}{hint}"
    )


def extract_valid_ipv4(raw_output: str) -> str | None:
    """Extract the first usable non-loopback, non-link-local IPv4 address from nmcli output."""
    for line in raw_output.splitlines():
        for chunk in line.split("|"):
            token = chunk.strip()
            if not token:
                continue
            candidate = token.split("/", 1)[0].strip()
            try:
                addr = ipaddress.IPv4Address(candidate)
            except ipaddress.AddressValueError:
                continue
            if addr.is_loopback or addr.is_unspecified or addr.is_link_local or addr.is_multicast:
                continue
            return str(addr)
    return None


def wait_for_gateway_ip(
    iface: str,
    timeout_s: float = GATEWAY_POLL_TIMEOUT_S,
    poll_interval_s: float = GATEWAY_POLL_INTERVAL_S,
) -> str:
    """Poll `nmcli -g IP4.ADDRESS device show <iface>` until a valid gateway IP appears."""
    deadline = time.monotonic() + timeout_s
    while True:
        proc = _run_nmcli("-g", "IP4.ADDRESS", "device", "show", iface)
        if proc.returncode == 0:
            ip_addr = extract_valid_ipv4(proc.stdout)
            if ip_addr is not None:
                return ip_addr

        now = time.monotonic()
        if now >= deadline:
            raise LauncherError(
                f"Timed out after {timeout_s:.1f}s waiting for an IPv4 gateway address on {iface}. "
                "Verify 'dnsmasq' is installed and check 'journalctl -u NetworkManager'."
            )
        time.sleep(min(poll_interval_s, max(0.0, deadline - now)))


def _escape_wifi_qr_field(value: str) -> str:
    escaped = value.replace("\\", "\\\\")
    for ch in (";", ",", '"', ":"):
        escaped = escaped.replace(ch, f"\\{ch}")
    return escaped


def format_wifi_qr_payload(ssid: str, password: str) -> str:
    """Format a standard WPA Wi-Fi QR payload (`WIFI:T:WPA;S:...;P:...;;`)."""
    return f"WIFI:T:WPA;S:{_escape_wifi_qr_field(ssid)};P:{_escape_wifi_qr_field(password)};;"


def _build_gf256_tables() -> tuple[list[int], list[int]]:
    exp = [0] * 512
    log = [0] * 256
    value = 1
    for i in range(255):
        exp[i] = value
        log[value] = i
        value <<= 1
        if value & 0x100:
            value ^= 0x11D
    for i in range(255, 512):
        exp[i] = exp[i - 255]
    return exp, log


_GF_EXP, _GF_LOG = _build_gf256_tables()


def _gf_mul(a: int, b: int) -> int:
    if a == 0 or b == 0:
        return 0
    return _GF_EXP[_GF_LOG[a] + _GF_LOG[b]]


def _rs_generator_poly(degree: int) -> list[int]:
    poly = [1]
    for i in range(degree):
        next_poly = [0] * (len(poly) + 1)
        root = _GF_EXP[i]
        for j, coef in enumerate(poly):
            next_poly[j] ^= coef
            next_poly[j + 1] ^= _gf_mul(coef, root)
        poly = next_poly
    return poly


def _rs_remainder(data: Sequence[int], ec_len: int) -> list[int]:
    gen = _rs_generator_poly(ec_len)
    rem = [0] * ec_len
    for byte in data:
        factor = byte ^ rem.pop(0)
        rem.append(0)
        for idx, g_coef in enumerate(gen[1:]):
            rem[idx] ^= _gf_mul(g_coef, factor)
    return rem


def _qr_mask_bit(mask_id: int, r: int, c: int) -> bool:
    if mask_id == 0:
        return (r + c) % 2 == 0
    if mask_id == 1:
        return r % 2 == 0
    if mask_id == 2:
        return c % 3 == 0
    if mask_id == 3:
        return (r + c) % 3 == 0
    if mask_id == 4:
        return (r // 2 + c // 3) % 2 == 0
    if mask_id == 5:
        return ((r * c) % 2) + ((r * c) % 3) == 0
    if mask_id == 6:
        return (((r * c) % 2) + ((r * c) % 3)) % 2 == 0
    return (((r + c) % 2) + ((r * c) % 3)) % 2 == 0


def _compute_qr_format_bits(mask_id: int) -> int:
    # ECC Level L indicator is 0b01.
    data = (0b01 << 3) | mask_id
    value = data << 10
    for bit_pos in range(14, 9, -1):
        if value & (1 << bit_pos):
            value ^= 0x537 << (bit_pos - 10)
    return ((data << 10) | value) ^ 0x5412


def _write_qr_format_bits(matrix: list[list[bool]], mask_id: int) -> None:
    size = len(matrix)
    fmt = _compute_qr_format_bits(mask_id)
    copy1 = (
        (8, 0), (8, 1), (8, 2), (8, 3), (8, 4), (8, 5), (8, 7), (8, 8),
        (7, 8), (5, 8), (4, 8), (3, 8), (2, 8), (1, 8), (0, 8),
    )
    copy2 = (
        (size - 1, 8), (size - 2, 8), (size - 3, 8), (size - 4, 8),
        (size - 5, 8), (size - 6, 8), (size - 7, 8),
        (8, size - 8), (8, size - 7), (8, size - 6), (8, size - 5),
        (8, size - 4), (8, size - 3), (8, size - 2), (8, size - 1),
    )
    for i, ((r1, c1), (r2, c2)) in enumerate(zip(copy1, copy2)):
        bit = bool((fmt >> (14 - i)) & 1)
        matrix[r1][c1] = bit
        matrix[r2][c2] = bit


def _qr_line_penalty(line: Sequence[bool]) -> int:
    score = 0
    run_len = 1
    for idx in range(1, len(line)):
        if line[idx] == line[idx - 1]:
            run_len += 1
        else:
            if run_len >= 5:
                score += 3 + (run_len - 5)
            run_len = 1
    if run_len >= 5:
        score += 3 + (run_len - 5)

    for start in range(len(line) - 10):
        window = tuple(line[start : start + 11])
        if window == _QR_FINDER_LIKE_A or window == _QR_FINDER_LIKE_B:
            score += 40
    return score


def _qr_penalty_score(matrix: Sequence[Sequence[bool]]) -> int:
    size = len(matrix)
    score = 0
    dark_count = 0

    for r in range(size):
        row = matrix[r]
        score += _qr_line_penalty(row)
        dark_count += sum(1 for cell in row if cell)

    for c in range(size):
        col = [matrix[r][c] for r in range(size)]
        score += _qr_line_penalty(col)

    for r in range(size - 1):
        for c in range(size - 1):
            val = matrix[r][c]
            if (
                matrix[r][c + 1] == val
                and matrix[r + 1][c] == val
                and matrix[r + 1][c + 1] == val
            ):
                score += 3

    total = size * size
    k = abs(dark_count * 20 - total * 10) // total
    score += k * 10
    return score


def _build_qr_function_modules(
    size: int,
    align_center: int | None,
) -> tuple[list[list[bool]], list[list[bool]]]:
    modules = [[False] * size for _ in range(size)]
    reserved = [[False] * size for _ in range(size)]

    def set_fn(r: int, c: int, val: bool) -> None:
        modules[r][c] = val
        reserved[r][c] = True

    def place_finder(top: int, left: int) -> None:
        for dr in range(-1, 8):
            for dc in range(-1, 8):
                r, c = top + dr, left + dc
                if not (0 <= r < size and 0 <= c < size):
                    continue
                if 0 <= dr <= 6 and 0 <= dc <= 6:
                    on_border = dr in (0, 6) or dc in (0, 6)
                    in_center = 2 <= dr <= 4 and 2 <= dc <= 4
                    set_fn(r, c, on_border or in_center)
                else:
                    set_fn(r, c, False)

    place_finder(0, 0)
    place_finder(0, size - 7)
    place_finder(size - 7, 0)

    for i in range(8, size - 8):
        val = i % 2 == 0
        set_fn(6, i, val)
        set_fn(i, 6, val)

    if align_center is not None:
        for dr in range(-2, 3):
            for dc in range(-2, 3):
                is_dark = max(abs(dr), abs(dc)) != 1
                set_fn(align_center + dr, align_center + dc, is_dark)

    set_fn(size - 8, 8, True)

    for i in range(9):
        if i != 6:
            reserved[8][i] = True
            reserved[i][8] = True
    for i in range(8):
        reserved[8][size - 1 - i] = True
        reserved[size - 1 - i][8] = True

    return modules, reserved


def encode_qr_matrix(payload: str) -> list[list[bool]] | None:
    """Encode UTF-8 text into a QR Code matrix (Byte mode, ECC Level L, Versions 1-6)."""
    data_bytes = payload.encode("utf-8")
    selected = None
    for spec in _QR_VERSIONS:
        _, _, total_data_cw, _, _, _ = spec
        max_bytes = (total_data_cw * 8 - 12) // 8
        if len(data_bytes) <= max_bytes:
            selected = spec
            break
    if selected is None:
        return None

    _, size, total_data_cw, ec_cw_per_block, num_blocks, align_center = selected

    bits: list[int] = []

    def append_bits(value: int, width: int) -> None:
        for shift in range(width - 1, -1, -1):
            bits.append((value >> shift) & 1)

    append_bits(0b0100, 4)  # Byte mode
    append_bits(len(data_bytes), 8)
    for byte in data_bytes:
        append_bits(byte, 8)

    max_bits = total_data_cw * 8
    terminator_len = min(4, max_bits - len(bits))
    append_bits(0, terminator_len)
    while len(bits) % 8 != 0:
        bits.append(0)

    data_cw = [
        int("".join(str(b) for b in bits[i : i + 8]), 2)
        for i in range(0, len(bits), 8)
    ]
    pad_bytes = (0xEC, 0x11)
    pad_idx = 0
    while len(data_cw) < total_data_cw:
        data_cw.append(pad_bytes[pad_idx % 2])
        pad_idx += 1

    block_size = total_data_cw // num_blocks
    data_blocks = [
        data_cw[i * block_size : (i + 1) * block_size]
        for i in range(num_blocks)
    ]
    ec_blocks = [_rs_remainder(block, ec_cw_per_block) for block in data_blocks]

    interleaved: list[int] = []
    for i in range(block_size):
        for block in data_blocks:
            interleaved.append(block[i])
    for i in range(ec_cw_per_block):
        for ec_block in ec_blocks:
            interleaved.append(ec_block[i])

    stream_bits: list[bool] = []
    for cw in interleaved:
        for shift in range(7, -1, -1):
            stream_bits.append(bool((cw >> shift) & 1))

    base_modules, reserved = _build_qr_function_modules(size, align_center)
    bit_idx = 0
    col = size - 1
    upward = True
    while col > 0:
        if col == 6:
            col -= 1
        row_iter = range(size - 1, -1, -1) if upward else range(size)
        for row in row_iter:
            for dc in (0, -1):
                c = col + dc
                if not reserved[row][c] and bit_idx < len(stream_bits):
                    base_modules[row][c] = stream_bits[bit_idx]
                    bit_idx += 1
        upward = not upward
        col -= 2

    best_matrix: list[list[bool]] | None = None
    best_score: int | None = None
    for mask_id in range(8):
        candidate = [row[:] for row in base_modules]
        for r in range(size):
            for c in range(size):
                if not reserved[r][c] and _qr_mask_bit(mask_id, r, c):
                    candidate[r][c] = not candidate[r][c]
        _write_qr_format_bits(candidate, mask_id)
        score = _qr_penalty_score(candidate)
        if best_score is None or score < best_score:
            best_score = score
            best_matrix = candidate

    return best_matrix


def render_qr_terminal(
    payload: str,
    *,
    quiet_zone: int = 2,
    ansi: bool = False,
) -> str | None:
    """Render a QR code using compact Unicode half-blocks (light foreground, dark modules)."""
    matrix = encode_qr_matrix(payload)
    if matrix is None:
        return None

    size = len(matrix)
    padded_size = size + quiet_zone * 2
    padded = [[False] * padded_size for _ in range(padded_size)]
    for r in range(size):
        for c in range(size):
            padded[r + quiet_zone][c + quiet_zone] = matrix[r][c]

    block_map = {
        (False, False): "█",
        (False, True): "▀",
        (True, False): "▄",
        (True, True): " ",
    }
    lines: list[str] = []
    for r in range(0, padded_size, 2):
        chars = []
        for c in range(padded_size):
            top = padded[r][c]
            bottom = padded[r + 1][c] if r + 1 < padded_size else False
            chars.append(block_map[(top, bottom)])
        line = "".join(chars)
        if ansi:
            lines.append(f"\x1b[40;37;1m{line}\x1b[0m")
        else:
            lines.append(line)
    return "\n".join(lines)


def _format_band_label(band: str, channel: int | None) -> str:
    band_text = "5 GHz (a)" if band == "a" else "2.4 GHz (bg)"
    channel_text = "auto" if channel is None else f"channel {channel}"
    return f"{band_text}, {channel_text}"


def format_banner(
    hotspot: ActiveHotspot,
    port: int,
    *,
    show_qr: bool = True,
    use_ansi: bool = False,
) -> str:
    """Format the startup summary banner for the active hotspot and sync server."""
    ws_url = f"ws://{hotspot.gateway_ip}:{port}/ws"
    lines = [
        "=" * 56,
        "  Monotonic Sync Server — Local Wi-Fi Hotspot Ready",
        "=" * 56,
        f"  Interface : {hotspot.iface}",
        f"  SSID      : {hotspot.ssid}",
        f"  Password  : {hotspot.password}",
        f"  Band      : {_format_band_label(hotspot.band, hotspot.channel)}",
        f"  Gateway   : {hotspot.gateway_ip}",
        f"  WebSocket : {ws_url}",
        "=" * 56,
    ]
    if show_qr:
        qr_payload = format_wifi_qr_payload(hotspot.ssid, hotspot.password)
        qr_art = render_qr_terminal(qr_payload, ansi=use_ansi)
        if qr_art is not None:
            lines.append("  Scan to join Wi-Fi hotspot:")
            lines.append("")
            for qr_line in qr_art.splitlines():
                lines.append(f"  {qr_line}")
            lines.append("")
            lines.append("=" * 56)
    lines.append("  Press Ctrl+C to stop server and restore Wi-Fi.")
    lines.append("=" * 56)
    return "\n".join(lines)


def build_uvicorn_command(port: int) -> list[str]:
    """Build the Uvicorn command using the active Python interpreter."""
    return [
        sys.executable,
        "-m",
        "uvicorn",
        UVICORN_APP_TARGET,
        "--host",
        "0.0.0.0",
        "--port",
        str(port),
    ]


def build_uvicorn_env(
    port: int,
    *,
    advertise_host: str | None = None,
    base_env: Mapping[str, str] | None = None,
) -> dict[str, str]:
    """Build child environment for Uvicorn with PORT and optional ADVERTISE_HOST."""
    child_env = dict(os.environ if base_env is None else base_env)
    child_env["PORT"] = str(port)
    if advertise_host is not None:
        child_env["ADVERTISE_HOST"] = advertise_host
    return child_env


def stop_uvicorn(
    proc: subprocess.Popen[Any],
    timeout_s: float = UVICORN_SHUTDOWN_TIMEOUT_S,
) -> None:
    """Gracefully terminate the Uvicorn child process so mDNS unregisters cleanly."""
    if proc.poll() is not None:
        return
    try:
        proc.terminate()
    except OSError:
        return
    try:
        proc.wait(timeout=timeout_s)
    except (subprocess.TimeoutExpired, KeyboardInterrupt):
        try:
            proc.kill()
        except OSError:
            return
        try:
            proc.wait(timeout=2.0)
        except (subprocess.TimeoutExpired, OSError, KeyboardInterrupt):
            pass
    except OSError:
        pass


def teardown_hotspot(
    profile_name: str,
    previous_connection: ActiveConnection | None,
) -> None:
    """Deactivate the hotspot profile and restore the previous Wi-Fi connection if any."""
    print(f"\nStopping hotspot '{profile_name}'...", flush=True)
    down_proc = _run_nmcli("connection", "down", profile_name)
    if down_proc.returncode != 0:
        print(
            f"Warning: failed to deactivate '{profile_name}': {_nmcli_error_text(down_proc)}",
            file=sys.stderr,
            flush=True,
        )

    if previous_connection is None:
        return

    restore_target = previous_connection.uuid or previous_connection.name
    display_name = previous_connection.name or previous_connection.uuid
    print(f"Restoring previous Wi-Fi connection '{display_name}'...", flush=True)
    up_proc = _run_nmcli("connection", "up", restore_target)
    if up_proc.returncode != 0:
        print(
            f"Warning: failed to restore Wi-Fi '{display_name}': {_nmcli_error_text(up_proc)}",
            file=sys.stderr,
            flush=True,
        )
    else:
        print(f"Restored Wi-Fi connection '{display_name}'.", flush=True)


def run_launcher(
    config: HotspotConfig,
    *,
    base_env: Mapping[str, str] | None = None,
) -> int:
    """Run the sync server in either dedicated hotspot mode or --no-hotspot mode."""
    is_main_thread = threading.current_thread() is threading.main_thread()
    prev_sigterm = None
    prev_sigint = None

    def _handle_sigterm(_signum: int, _frame: Any) -> None:
        raise _ShutdownSignal()

    if is_main_thread:
        prev_sigterm = signal.getsignal(signal.SIGTERM)
        prev_sigint = signal.getsignal(signal.SIGINT)
        signal.signal(signal.SIGTERM, _handle_sigterm)

    proc: subprocess.Popen[Any] | None = None
    hotspot_touched = False
    previous_connection: ActiveConnection | None = None
    return_code = 0

    try:
        if config.no_hotspot:
            cmd = build_uvicorn_command(config.port)
            child_env = build_uvicorn_env(config.port, base_env=base_env)
            print(
                f"Starting Monotonic sync server without hotspot on 0.0.0.0:{config.port}...",
                flush=True,
            )
            proc = subprocess.Popen(cmd, env=child_env, start_new_session=True)
            return_code = proc.wait()
        else:
            check_prerequisites()
            iface = config.iface or detect_wifi_interface()
            previous_connection = get_active_wifi_connection(iface, profile_name=PROFILE_NAME)

            hotspot_touched = True
            active_channel = activate_hotspot(
                iface=iface,
                ssid=config.ssid,
                password=config.password,
                band=config.band,
                channel=config.channel,
                profile_name=PROFILE_NAME,
            )
            gateway_ip = wait_for_gateway_ip(iface)
            hotspot = ActiveHotspot(
                iface=iface,
                profile_name=PROFILE_NAME,
                ssid=config.ssid,
                password=config.password,
                band=config.band,
                channel=active_channel,
                gateway_ip=gateway_ip,
            )
            use_ansi = sys.stdout.isatty() and "NO_COLOR" not in (
                os.environ if base_env is None else base_env
            )
            print(
                format_banner(
                    hotspot,
                    config.port,
                    show_qr=not config.no_qr,
                    use_ansi=use_ansi,
                ),
                flush=True,
            )

            cmd = build_uvicorn_command(config.port)
            child_env = build_uvicorn_env(
                config.port,
                advertise_host=gateway_ip,
                base_env=base_env,
            )
            proc = subprocess.Popen(cmd, env=child_env, start_new_session=True)
            return_code = proc.wait()
    except (KeyboardInterrupt, _ShutdownSignal):
        return_code = 0
    finally:
        if is_main_thread and hotspot_touched:
            signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            if proc is not None:
                stop_uvicorn(proc)
            if hotspot_touched:
                teardown_hotspot(PROFILE_NAME, previous_connection)
        finally:
            if is_main_thread:
                if prev_sigint is not None:
                    signal.signal(signal.SIGINT, prev_sigint)
                if prev_sigterm is not None:
                    signal.signal(signal.SIGTERM, prev_sigterm)

    return return_code


def main(argv: Sequence[str] | None = None) -> int:
    """CLI entry point registered as `host` in pyproject.toml."""
    try:
        config = parse_args(argv)
        return run_launcher(config)
    except LauncherError as exc:
        print(f"Error: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
