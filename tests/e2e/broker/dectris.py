# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
"""A stand-in for a DECTRIS detector: tools/fake_simplon.py answers the control interface, and the images are sent
from here, as the stream2 of the detector does. The broker takes the control interface on port 80 only."""

import sys

import cbor2
import urllib3
import zmq

from harness import HOST, SOURCE, Program, wait_for
from images import to_cbor_array

WIDTH, HEIGHT = 600, 500


class Detector(Program):
    def __init__(self, work, disarm_time=0):
        super().__init__("simplon", [sys.executable, str(SOURCE / "tools/fake_simplon.py"), "--width", str(WIDTH),
                                     "--height", str(HEIGHT), "--pixel-size", "75e-6",
                                     "--disarm-time", str(disarm_time)], work)
        self.context = zmq.Context()
        self.stream = self.context.socket(zmq.PUSH)
        self.stream.bind(f"tcp://{HOST}:31001")

    def stop(self):
        self.context.destroy(linger=0)
        super().stop()

    def setting(self, name):
        return urllib3.request("GET", f"http://{HOST}/detector/api/1.8.0/config/{name}").json()["value"]

    def commands(self):
        return urllib3.request("GET", f"http://{HOST}/commands").json()

    def command(self, name):
        """A command from somebody else than the broker under test."""
        assert urllib3.request("PUT", f"http://{HOST}/detector/api/1.8.0/command/{name}").status == 200

    def send(self, images, expected=None, missing=(), **start):
        """A whole series: the start message, the images and the end message; `start` changes the start message.
        A detector sends once it is armed: the last thing it is told before is the number of images.
        With `expected` the series is of that many images, of which only `images` come, and it is not ended.
        The images whose numbers are in `missing` are lost on the way."""
        wait_for(lambda: self.setting("nimages") == (expected or len(images)), "the detector is not armed")
        start = {
            "type": "start", "number_of_images": expected or len(images), "channels": ["default"],
            "image_size_x": WIDTH, "image_size_y": HEIGHT, "image_dtype": str(images.dtype), "saturation_value": 65534,
            "beam_center_x": 300.0, "beam_center_y": 250.0, "pixel_size_x": 75e-6, "pixel_size_y": 75e-6,
            "sensor_material": "Si", "sensor_thickness": 320e-6,
            "detector_description": "Replayed detector", "detector_serial_number": "replay-1",
        } | start
        self.messages(start, *[{"type": "image", "image_id": i, "start_time": [i, 1000], "stop_time": [i + 1, 1000],
                                "real_time": [1, 1000], "data": {"default": to_cbor_array(image)}}
                               for i, image in enumerate(images) if i not in missing])
        if expected is None:
            self.end()

    def end(self):
        self.messages({"type": "end"})

    def messages(self, *messages):
        series = {"series_id": 1, "series_unique_id": "series"}
        for message in messages:
            self.stream.send(cbor2.dumps(cbor2.CBORTag(55799, message | series)))
