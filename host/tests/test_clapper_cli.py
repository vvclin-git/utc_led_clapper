import json
from collections import deque

from clapper_cli import ClapperClient


class MockSerialTransport:
    def __init__(self):
        self.inbox: deque[str] = deque()
        self.locked = False
        self.last_set_time: dict | None = None
        self.last_test_offset: int | None = None

    def write_line(self, line: str) -> None:
        req = json.loads(line)
        cmd = req["cmd"]
        req_id = req.get("id")

        if cmd == "PING":
            self.inbox.append(json.dumps({"id": req_id, "ok": True, "cmd": "PING", "rx_mono_us": 1000, "tx_mono_us": 1050}))
        elif cmd == "SET_TIME":
            self.last_set_time = req
            self.inbox.append(json.dumps({"id": req_id, "ok": True, "cmd": "SET_TIME", "accepted": True, "error_us": 0}))
        elif cmd == "LOCK":
            self.locked = bool(req["locked"])
            self.inbox.append(json.dumps({"id": req_id, "ok": True, "cmd": "LOCK", "recording_lock": self.locked}))
        elif cmd == "TEST_OFFSET":
            self.last_test_offset = int(req["delta_ms"])
            self.inbox.append(json.dumps({"id": req_id, "ok": True, "cmd": "TEST_OFFSET", "delta_us": self.last_test_offset * 1000}))
        elif cmd == "GET_LOGS" and req.get("format") == "csv":
            self.inbox.append(json.dumps({"id": req_id, "ok": True, "cmd": "GET_LOGS", "format": "csv", "begin": True}))
            self.inbox.append("seq,boot_id,uptime_us,utc_iso,utc_ms,segment_id,event_type,param1,param2,detail")
            self.inbox.append("1,1,500000,,,0,BOOT,1,3,power_on")
            self.inbox.append("---END_CSV---")
        else:
            self.inbox.append(json.dumps({"id": req_id, "ok": True, "cmd": cmd}))

    def read_line(self) -> str:
        return self.inbox.popleft()

    def close(self) -> None:
        pass


def test_cli_ping_set_time_lock_and_logs():
    t = MockSerialTransport()
    client = ClapperClient(t)

    ping = client.measure_ping_rtt(count=4)
    assert ping["count"] == 4
    assert ping["min_us"] >= 0

    sync_res = client.sync_time_usb(samples=4, clock_fn=lambda: 1795766968.900)
    assert sync_res["device_response"]["accepted"] is True
    assert t.last_set_time is not None
    assert sync_res["u_sync_us"] == max(1, sync_res["ping_stats"]["min_us"] // 2)

    resp_lock, _ = client.send_command("LOCK", {"locked": True})
    assert resp_lock["recording_lock"] is True
    assert t.locked is True

    resp_off, _ = client.send_command("TEST_OFFSET", {"delta_ms": -50})
    assert resp_off["delta_us"] == -50000
    assert t.last_test_offset == -50

    csv_text = client.fetch_logs_csv()
    lines = csv_text.strip().splitlines()
    assert len(lines) == 2
    assert "BOOT" in lines[1]
