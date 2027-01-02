#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
"""A stand-in for a DECTRIS detector's SIMPLON control interface, for running jfjoch_broker without a
detector (demonstrations and tests). It answers the configuration and status requests the broker makes,
refuses a value that is not among the allowed values of its key, and answers the read of a key it does not
have with 404. Its state follows the commands as the state of a detector does:

    arm       ready with the internal trigger (ints); acquire with an external one, and idle again after the
              time of the images (nimages x ntrigger x frame_time)
    trigger   refused unless armed with the internal trigger and no trigger is running; acquire; answered
              when the time of nimages images has passed or the detector is disarmed; then ready if triggers
              remain (ntrigger), else idle
    disarm, cancel, abort   idle, in any state

A configuration write is accepted in any state. The images come from tools/jfjoch_stream2_replay, which
plays the detector's stream2.

    fake_simplon.py --width 2068 --height 2164 --pixel-size 75e-6 [--port 80]

The broker reaches SIMPLON on port 80, so this has to be able to bind it (e.g. run it as root in a
container on the host network).
"""

import argparse
import base64
import json
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--width", type=int, required=True)
    p.add_argument("--height", type=int, required=True)
    p.add_argument("--pixel-size", type=float, required=True, help="metres")
    p.add_argument("--sensor-thickness", type=float, default=320e-6, help="metres")
    p.add_argument("--sensor-material", default="Si")
    p.add_argument("--bit-depth", type=int, default=32)
    p.add_argument("--description", default="Replayed detector")
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--disarm-time", type=float, default=0, help="seconds the disarm command takes")
    a = p.parse_args()

    mask = base64.b64encode(bytes(4 * a.width * a.height)).decode()
    config = {
        "description": {"value": a.description},
        "detector_number": {"value": "replay-1"},
        "x_pixel_size": {"value": a.pixel_size},
        "y_pixel_size": {"value": a.pixel_size},
        "sensor_material": {"value": a.sensor_material},
        "sensor_thickness": {"value": a.sensor_thickness},
        "bit_depth_image": {"value": a.bit_depth},
        "x_pixels_in_detector": {"value": a.width},
        "y_pixels_in_detector": {"value": a.height},
        "frame_time": {"value": 0.01, "min": 0.0001},
        "count_time": {"value": 0.01, "min": 0.0001},
        "detector_readout_time": {"value": 0.0},
        "threshold_energy": {"value": 4000.0, "min": 1000.0},
        "photon_energy": {"value": 8000.0},
        "counting_mode": {"value": "normal", "allowed_values": ["normal", "retrigger"]},
        "trigger_mode": {"value": "ints", "allowed_values": ["eies", "exte", "extg", "exts", "inte", "ints"]},
        "roi_mode": {"value": "disabled", "allowed_values": ["disabled"]},
        "compression": {"value": "bslz4", "allowed_values": ["lz4", "bslz4", "none", "experimental-bszstd"]},
        "nimages": {"value": 1},
        "ntrigger": {"value": 1},
        "software_version": {"value": "stand-in"},
        "pixel_mask": {"value": {"shape": [a.height, a.width], "type": "uint32", "data": mask}},
    }
    status = {"state": {"value": "idle"}, "humidity": {"value": 0.0}, "temperature": {"value": 25.0}}

    commands = []
    # Held for every change of the state; a running trigger waits on it for its images or the disarm
    changed = threading.Condition()
    armed = {"triggers_left": 0, "trigger_running": False, "series_end": 0.0}

    def set_state(state):
        status["state"]["value"] = state

    def images_time():
        return config["nimages"]["value"] * config["frame_time"]["value"]

    def state():
        with changed:
            # An externally triggered series is over by itself
            if status["state"]["value"] == "acquire" and not armed["trigger_running"] \
                    and time.monotonic() >= armed["series_end"]:
                set_state("idle")
            return status["state"]

    def command(name):
        """Does what the command asks for; False if the detector refuses it."""
        internal = config["trigger_mode"]["value"] == "ints"
        with changed:
            commands.append(name)
            if name == "initialize":
                armed["triggers_left"] = 0
                set_state("idle")
            elif name == "arm":
                armed["triggers_left"] = config["ntrigger"]["value"]
                armed["series_end"] = time.monotonic() + images_time() * config["ntrigger"]["value"]
                set_state("ready" if internal else "acquire")
            elif name in ("disarm", "cancel", "abort"):
                armed["triggers_left"] = 0
                set_state("idle")
                changed.notify_all()
            elif name == "trigger":
                if not internal or armed["triggers_left"] == 0 or armed["trigger_running"]:
                    return False
                armed["trigger_running"] = True
                set_state("acquire")
                changed.wait_for(lambda: armed["triggers_left"] == 0, images_time())
                armed["trigger_running"] = False
                if armed["triggers_left"] > 0:
                    armed["triggers_left"] -= 1
                    set_state("ready" if armed["triggers_left"] > 0 else "idle")
        if name == "disarm":
            time.sleep(a.disarm_time)
        return True

    class Handler(BaseHTTPRequestHandler):
        def reply(self, body, code=200):
            data = json.dumps(body).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            parts = self.path.strip("/").split("/")   # module/api/version/task/key
            key = parts[-1]
            if parts == ["commands"]:   # not SIMPLON: the commands received so far, for a test to follow
                self.reply(commands)
            elif len(parts) >= 5 and parts[3] == "status":
                self.reply(state() if key == "state" else status.get(key, {"value": 0}))
            elif key in config:
                self.reply(config[key])
            else:
                self.reply(f"{key} not found", 404)

        def do_POST(self):
            parts = self.path.strip("/").split("/")
            length = int(self.headers.get("Content-Length", 0))
            body = self.rfile.read(length) if length else b""
            if len(parts) >= 5 and parts[3] == "config" and body:
                value = json.loads(body)["value"]
                allowed = config.get(parts[-1], {}).get("allowed_values") if parts[0] == "detector" else None
                if allowed and value not in allowed:
                    return self.reply(f"{parts[-1]} {value!r} not allowed. allowed: {allowed}", 400)
                config.setdefault(parts[-1], {})["value"] = value
            if len(parts) >= 5 and parts[3] == "command" and not command(parts[-1]):
                return self.reply(f"could not send {parts[-1]}", 500)
            self.reply([])

        do_PUT = do_POST

        def log_message(self, fmt, *args):
            pass

    ThreadingHTTPServer(("0.0.0.0", a.port), Handler).serve_forever()


if __name__ == "__main__":
    main()
