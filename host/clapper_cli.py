"""USB Serial JSON-line host utility for CTK-TIME LED Clapper V1.1."""

from __future__ import annotations

import argparse
import json
import statistics
import sys
import time
import urllib.request
from pathlib import Path
from typing import Any, Callable, Protocol


class LineTransport(Protocol):
    def write_line(self, line: str) -> None: ...
    def read_line(self) -> str: ...
    def close(self) -> None: ...


class SerialTransport:
    def __init__(self, port: str, baud: int = 115200, timeout: float = 2.0):
        import serial

        self._ser = serial.Serial()
        self._ser.port = port
        self._ser.baudrate = baud
        self._ser.timeout = timeout
        self._ser.dtr = False
        self._ser.rts = False
        self._ser.open()
        self._ser.reset_input_buffer()

    def write_line(self, line: str) -> None:
        self._ser.write((line.rstrip("\r\n") + "\n").encode("utf-8"))
        self._ser.flush()

    def read_line(self) -> str:
        raw = self._ser.readline()
        if not raw:
            raise TimeoutError("Timed out waiting for response from device")
        return raw.decode("utf-8", errors="replace").rstrip("\r\n")

    def close(self) -> None:
        self._ser.close()


class ClapperClient:
    def __init__(self, transport: LineTransport):
        self.transport = transport
        self._next_id = 1

    def send_command(self, cmd: str, params: dict[str, Any] | None = None) -> tuple[dict[str, Any], int]:
        req: dict[str, Any] = {"id": self._next_id, "cmd": cmd}
        self._next_id += 1
        if params:
            req.update(params)
        payload = json.dumps(req, separators=(",", ":"))
        t0 = time.perf_counter_ns()
        deadline = time.monotonic() + 3.0
        self.transport.write_line(payload)
        while time.monotonic() < deadline:
            line = self.transport.read_line().strip()
            if not line or not line.startswith("{"):
                continue
            try:
                resp = json.loads(line)
            except json.JSONDecodeError:
                continue
            # Skip unsolicited stream telemetry packets if STREAM was left on
            if resp.get("event") == "telemetry" and "cmd" not in resp:
                continue
            t1 = time.perf_counter_ns()
            rtt_us = (t1 - t0) // 1000
            return resp, rtt_us
        raise TimeoutError(f"Timed out waiting for JSON response to {cmd}")

    def measure_ping_rtt(self, count: int = 8) -> dict[str, Any]:
        rtts_us: list[int] = []
        for _ in range(count):
            resp, rtt_us = self.send_command("PING")
            if not resp.get("ok"):
                raise RuntimeError(f"PING failed: {resp}")
            rtts_us.append(rtt_us)
        ordered = sorted(rtts_us)
        p95_idx = min(len(ordered) - 1, int(0.95 * (len(ordered) - 1)))
        return {
            "count": count,
            "rtts_us": rtts_us,
            "min_us": ordered[0],
            "median_us": int(statistics.median(ordered)),
            "p95_us": ordered[p95_idx],
            "max_us": ordered[-1],
        }

    def sync_time_usb(
        self,
        samples: int = 8,
        clock_fn: Callable[[], float] = time.time,
    ) -> dict[str, Any]:
        ping_stats = self.measure_ping_rtt(count=samples)
        u_sync_us = max(1, ping_stats["min_us"] // 2)
        host_us = int(clock_fn() * 1_000_000)
        target_epoch_us = host_us + u_sync_us
        resp, rtt_us = self.send_command(
            "SET_TIME",
            {"epoch_us": target_epoch_us, "u_sync_us": u_sync_us},
        )
        return {
            "ping_stats": ping_stats,
            "u_sync_us": u_sync_us,
            "sent_epoch_us": target_epoch_us,
            "set_time_rtt_us": rtt_us,
            "device_response": resp,
        }

    def fetch_logs_csv(self) -> str:
        resp, _ = self.send_command("GET_LOGS", {"format": "csv"})
        if not resp.get("ok"):
            raise RuntimeError(f"GET_LOGS failed: {resp}")
        lines: list[str] = []
        while True:
            line = self.transport.read_line()
            if line == "---END_CSV---":
                break
            if line.startswith("["):
                continue
            lines.append(line)
        return "\n".join(lines) + ("\n" if lines else "")

    def run_bench(
        self,
        duration_s: float = 60.0,
        poll_url: str | None = None,
    ) -> dict[str, Any]:
        start = time.monotonic()
        end_t = start + duration_s
        last_status: dict[str, Any] = {}
        http_ok = 0
        http_fail = 0

        while time.monotonic() < end_t:
            resp, _ = self.send_command("GET_STATUS")
            if resp.get("ok"):
                last_status = resp
            if poll_url:
                try:
                    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                    with opener.open(poll_url.rstrip("/") + "/api/status", timeout=2.0) as r:
                        if r.status == 200:
                            http_ok += 1
                        else:
                            http_fail += 1
                except Exception:
                    http_fail += 1
            time.sleep(1.0)

        led = last_status.get("led", {})
        p99_us = led.get("lateness_p99_us", 0)
        max_us = led.get("lateness_max_us", 0)
        missed = led.get("missed_slots", 0)
        stalls = last_status.get("flash_stalls", 0)

        passed = (p99_us <= 2000) and (max_us <= 5000) and (missed == 0) and (stalls == 0)
        return {
            "passed": passed,
            "duration_s": duration_s,
            "lateness_p99_us": p99_us,
            "lateness_max_us": max_us,
            "missed_slots": missed,
            "flash_stalls": stalls,
            "http_ok": http_ok,
            "http_fail": http_fail,
            "last_status": last_status,
        }


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)

    def add_port_arg(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("--port", required=True, help="Serial port (e.g. COM5 or /dev/ttyACM0)")
        sp.add_argument("--baud", type=int, default=115200)

    sp_ping = sub.add_parser("ping", help="Measure USB serial round-trip latency")
    add_port_arg(sp_ping)
    sp_ping.add_argument("--count", type=int, default=8)

    for name in ("status", "time", "config", "sync-ntp", "reset-wifi", "restart"):
        sp = sub.add_parser(name)
        add_port_arg(sp)

    sp_set = sub.add_parser("set-time", help="Synchronize device UTC via USB with RTT compensation")
    add_port_arg(sp_set)
    sp_set.add_argument("--samples", type=int, default=8)

    sp_lock = sub.add_parser("lock", help="Toggle Recording Lock (on/off)")
    add_port_arg(sp_lock)
    sp_lock.add_argument("state", choices=("on", "off"))

    sp_off = sub.add_parser("test-offset", help="Inject synthetic offset (ms) for D29 fault testing")
    add_port_arg(sp_off)
    sp_off.add_argument("delta_ms", type=int)

    sp_logs = sub.add_parser("logs", help="Download device event logs")
    add_port_arg(sp_logs)
    sp_logs.add_argument("--format", choices=("csv", "json"), default="csv")
    sp_logs.add_argument("--limit", type=int, default=200)
    sp_logs.add_argument("--output", type=Path, default=None)

    sp_bench = sub.add_parser("bench", help="Poll device timing stats and check acceptance targets")
    add_port_arg(sp_bench)
    sp_bench.add_argument("--duration", type=float, default=60.0)
    sp_bench.add_argument("--poll-url", default=None, help="Optional http://IP to load UI at 1 Hz")

    sp_reset = sub.add_parser("factory-reset", help="Erase device settings and logs")
    add_port_arg(sp_reset)
    sp_reset.add_argument("--confirm", action="store_true", required=True)

    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    transport = SerialTransport(args.port, baud=args.baud)
    client = ClapperClient(transport)
    try:
        cmd = args.command
        if cmd == "ping":
            out = client.measure_ping_rtt(count=args.count)
        elif cmd == "status":
            out, _ = client.send_command("GET_STATUS")
        elif cmd == "time":
            out, _ = client.send_command("GET_TIME")
        elif cmd == "config":
            out, _ = client.send_command("GET_CONFIG")
        elif cmd == "sync-ntp":
            out, _ = client.send_command("SYNC_NTP")
        elif cmd == "reset-wifi":
            out, _ = client.send_command("RESET_WIFI")
        elif cmd == "restart":
            out, _ = client.send_command("RESTART")
        elif cmd == "factory-reset":
            out, _ = client.send_command("FACTORY_RESET", {"confirm": True})
        elif cmd == "set-time":
            out = client.sync_time_usb(samples=args.samples)
        elif cmd == "lock":
            out, _ = client.send_command("LOCK", {"locked": args.state == "on"})
        elif cmd == "test-offset":
            out, _ = client.send_command("TEST_OFFSET", {"delta_ms": args.delta_ms})
        elif cmd == "logs":
            if args.format == "csv":
                csv_text = client.fetch_logs_csv()
                if args.output:
                    args.output.write_text(csv_text, encoding="utf-8")
                    print(f"Wrote CSV logs to {args.output}")
                else:
                    sys.stdout.write(csv_text)
                return 0
            out, _ = client.send_command("GET_LOGS", {"format": "json", "limit": args.limit})
            if args.output:
                args.output.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8")
                print(f"Wrote JSON logs to {args.output}")
                return 0
        elif cmd == "bench":
            out = client.run_bench(duration_s=args.duration, poll_url=args.poll_url)
            print(json.dumps(out, indent=2))
            return 0 if out["passed"] else 1
        else:
            parser.error(f"Unknown command: {cmd}")
            return 2

        print(json.dumps(out, indent=2))
        return 0 if out.get("ok", True) else 1
    finally:
        transport.close()


if __name__ == "__main__":
    raise SystemExit(main())
