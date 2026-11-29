"""Exercise the physical board's LVGL input path through explicit synthetic samples.

Requires phone_ai_monitor.py; never opens or resets a serial port itself.
This verifies mapping/hit testing, not the touch sensor or finger accuracy.
"""
import argparse
import json
from pathlib import Path
import re
import time
import urllib.request

from phone_ui_capture import Snapshot


class Bench:
    def __init__(self, monitor, output):
        self.monitor = monitor.rstrip("/")
        self.output = output
        output.mkdir(parents=True, exist_ok=False)
        self.timeline = (output / "commands.jsonl").open("w", encoding="utf8", buffering=1)

    def api(self, path, **body):
        request = urllib.request.Request(self.monitor + "/" + path,
            json.dumps({"port": "COM3", **body}).encode(), {"Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=10) as response:
            return json.load(response)

    def tail(self, since):
        return [v for v in self.api("tail", count=12000) if v["time"] >= since]

    def wait(self, since, pattern, timeout=12):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            for item in self.tail(since):
                if any(fault in item["line"] for fault in
                       ("Guru Meditation", "assert failed", "panic_abort", "stack overflow")):
                    raise RuntimeError(item["line"])
                if re.search(pattern, item["line"]):
                    return item
            time.sleep(.04)
        raise TimeoutError(pattern)

    def send(self, command):
        result = self.api("command", command=command)
        self.timeline.write(json.dumps({"command": command, **result}) + "\n")
        return result["time"]

    def command(self, command):
        start = self.send(command)
        self.wait(start, r"^UI_COMMAND_END")
        return self.tail(start)

    def status(self, command, prefix):
        lines = self.command(command)
        line = next(v["line"] for v in lines if v["line"].startswith(prefix))
        return dict(re.findall(r"(\w+)=([^ ]*)", line))

    def tap(self, x, y, expect=None):
        # Independent inverse of the board's physical LCD flush.
        start = self.send(f"ui touch raw {319-y} {x}")
        self.wait(start, r"^TOUCH_QUEUED")
        self.wait(start, r"board_touch: injection_done")
        if expect:
            return self.wait(start, expect)
        return None

    def control(self, action):
        lines = self.command("ui controls")
        for item in lines:
            fields = dict(re.findall(r"(\w+)=(-?\d+)", item["line"]))
            if (item["line"].startswith("UI_CONTROL ") and
                fields.get("action") == str(action) and fields.get("enabled") == "1"):
                return (int(fields["x"]) + int(fields["width"]) // 2,
                        int(fields["y"]) + int(fields["height"]) // 2)
        raise RuntimeError(f"visible enabled action={action} missing")

    def screenshot(self, name):
        start = self.send("ui screenshot")
        end = time.monotonic() + 45
        seen, shot = set(), None
        while time.monotonic() < end:
            for item in self.tail(start):
                key = (item["time"], item["line"])
                if key in seen:
                    continue
                seen.add(key)
                line = item["line"]
                if line.startswith("UI_SNAPSHOT_BEGIN"):
                    shot = Snapshot(line)
                elif line.startswith("UI_PIXELS") and shot:
                    shot.chunk(line)
                elif line.startswith("UI_SNAPSHOT_END") and shot:
                    shot.finish(line)
                    shot.save(self.output / name)
                    return
                elif line.startswith("UI_SNAPSHOT_ERROR"):
                    raise RuntimeError(line)
            time.sleep(.1)
        raise TimeoutError("snapshot")

    def run(self, seconds):
        result = {"scope": "synthetic native coordinates through real board LVGL input",
                  "physical_touch": "NOT_RUN", "requested_seconds": seconds,
                  "start_time": time.time(), "completed_taps": 0}
        try:
            self.command("ui touch grid off")
            self.command("ui home")
            self.command("ui touch reset")
            initial = self.status("ui touch status", "TOUCH_STATUS")
            if initial["initialized"] != "1":
                raise RuntimeError("touch input not initialized")
            self.command("ui touch grid on")
            for i in range(9):
                self.tap(32 + i % 3 * 208, 72 + i // 3 * 104,
                         rf"board_touch: grid_hit point={i+1} source=injected")
            grid = self.status("ui touch status", "TOUCH_STATUS")
            result["grid"] = grid
            if grid["injected_mask"] != "511" or grid["physical_mask"] != "0":
                raise RuntimeError("nine-point hit test incomplete or mixed with physical touches")
            self.screenshot("touch-grid.png")
            self.command("ui touch grid off")
            for command in ("ui touch raw -1 0", "ui touch raw 320 0", "ui touch raw 0 480",
                            "ui touch tap 480 320", "ui touch raw 999999999999 1"):
                sent = self.send(command)
                self.wait(sent, r"^TOUCH_ERROR")
            result["grid_and_snapshot_touch"] = self.status("ui touch status", "TOUCH_STATUS")
            self.command("ui touch reset")
            before = self.status("ui status", "UI_STATUS")
            result["before"] = before
            started = time.monotonic()
            next_click = started
            # Settings -> Records -> Settings -> Home uses no network scan,
            # NVS writes, playback, recording deletion or call commands.
            actions = [(0, 1), (2, 7), (0, 1), (1, 0)]
            while time.monotonic() - started < seconds:
                if time.monotonic() < next_click:
                    time.sleep(min(.2, next_click-time.monotonic()))
                    continue
                action, page = actions[result["completed_taps"] % len(actions)]
                self.tap(*self.control(action), expect=rf"phone_ui: pointer_click action={action} ")
                status = self.status("ui status", "UI_STATUS")
                if status["page"] != str(page):
                    raise RuntimeError(f"action={action} expected page={page}, actual {status}")
                result["completed_taps"] += 1
                if result["completed_taps"] % 20 == 0:
                    print(f'TOUCH_PROGRESS taps={result["completed_taps"]} elapsed={time.monotonic()-started:.1f}s', flush=True)
                next_click += 3
            result["elapsed_seconds"] = round(time.monotonic() - started, 3)
            result["after"] = self.status("ui status", "UI_STATUS")
            result["touch"] = self.status("ui touch status", "TOUCH_STATUS")
            delta = int(result["after"]["pointer_clicks"]) - int(before["pointer_clicks"])
            if delta != result["completed_taps"]:
                raise RuntimeError(f"pointer callbacks={delta}, expected={result['completed_taps']}")
            touch = result["touch"]
            for name in ("errors", "rejected", "physical_down", "physical_up", "pending", "down",
                         "overflows", "queued"):
                if int(touch[name]):
                    raise RuntimeError(f"unexpected touch counter {name}={touch[name]}")
            if int(touch["injected_down"]) != int(touch["injected_up"]):
                raise RuntimeError("unbalanced input press/release")
            result["result"] = "PASS"
        except Exception as exc:
            result["result"] = "FAIL"
            result["error"] = str(exc)
            raise
        finally:
            (self.output / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf8")
            self.timeline.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--monitor", default="http://127.0.0.1:7330")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seconds", type=float, default=300)
    args = parser.parse_args()
    if not 5 <= args.seconds <= 600:
        parser.error("seconds must be between 5 and 600")
    Bench(args.monitor, args.output).run(args.seconds)


if __name__ == "__main__":
    main()
