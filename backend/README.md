# Monotonic Backend

Authoritative FastAPI + WebSocket monotonic clock sync server for the Monotonic ensemble metronome.

## Setup

```bash
cd backend
uv sync --extra dev
```

## Dedicated 5 GHz Wi-Fi Hotspot Launcher (Linux)

On Linux with NetworkManager, `uv run host` starts a reusable 5 GHz AP profile (`syncmetro-ap`), launches the sync server with `ADVERTISE_HOST` set to the hotspot gateway IP (typically `10.42.0.1`), prints a scannable Wi-Fi QR code, and restores your previous Wi-Fi connection on `Ctrl+C`.

### Prerequisite

NetworkManager `ipv4.method=shared` requires `dnsmasq` for DHCP:

* **Arch Linux:** `sudo pacman -S dnsmasq`
* **Debian / Ubuntu:** `sudo apt install dnsmasq-base`
* **Fedora:** `sudo dnf install dnsmasq`

### Usage

```bash
cd backend
uv run host
```

Common flags and environment variables:

* `--ssid <name>` / `HOTSPOT_SSID` (default: `monotonic-5G`)
* `--password <pass>` / `HOTSPOT_PASSWORD` (default: `monotonic`, min 8 chars)
* `--port <port>` / `PORT` (default: `8000`)
* `--band a|bg` (default: `a` for 5 GHz; use `bg` for 2.4 GHz fallback)
* `--channel <num>` (default on 5 GHz tries `36`, `149`, then auto)
* `--iface <device>` (auto-detected via `nmcli` if omitted)
* `--no-hotspot` (launch Uvicorn normally without modifying NetworkManager)
* `--no-qr` (hide the terminal Wi-Fi QR code)

If 5 GHz AP mode is rejected by your Wi-Fi driver or regulatory domain, check `iw reg get` or retry with:

```bash
cd backend
uv run host --band bg
```

## Standard / Cloud Server

```bash
cd backend
uv run uvicorn app.main:app --host 0.0.0.0 --port 8000
```

For cloud deployments, keep `--workers 1` and set `DISABLE_MDNS=1`:

```bash
DISABLE_MDNS=1 uvicorn app.main:app --host 0.0.0.0 --port ${PORT:-8000} --workers 1
```

## Running Tests

```bash
cd backend
uv run pytest -v
```
