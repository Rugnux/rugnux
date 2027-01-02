# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
"""Collections from a DECTRIS detector, played by dectris.py. Here the broker analyses the images itself, so the
numbers it answers can be compared with numpy."""

import signal
import socket
import threading
import time

import h5py
import hdf5plugin  # noqa: F401 - the filters for h5py
import numpy as np
import pytest

import jfjoch_client as jf
from dectris import HEIGHT, WIDTH, Detector
from harness import HOST, Broker, dataset, wait_for
from images import HC

Y, X = np.mgrid[:HEIGHT, :WIDTH]
SPOTS = [(x, y) for x in (100, 200, 400, 500) for y in (60, 130, 200, 300, 370, 440)]


def images_with_spots(n_images):
    """Background of 5 counts and spots of 3 x 3 pixels: i + 10 spots in image i."""
    images = np.random.default_rng(20261228).poisson(5, (n_images, HEIGHT, WIDTH)).astype(np.uint16)
    for i, image in enumerate(images):
        for x, y in SPOTS[:10 + i]:
            image[y - 1:y + 2, x - 1:x + 2] += 500
    return images


@pytest.fixture
def detector(tmp_path, request):
    try:
        with socket.create_server((HOST, 80)):
            pass
    except PermissionError:
        pytest.skip("port 80 is not allowed: run as root, or where 'unshare -rn' works")
    detector = Detector(tmp_path, disarm_time=getattr(request, "param", 0))
    yield detector
    detector.stop()


@pytest.fixture
def broker(detector, tmp_path):
    broker = Broker(
        tmp_path, detector=[{"description": "DECTRIS", "serial_number": "-", "type": "DECTRIS", "hostname": [HOST]}],
        detector_settings={"frame_time_us": 1000, "internal_frame_generator": False},
        dark_mask={"detector_threshold_keV": 4, "frame_time_us": 1000, "number_of_frames": 0,  # none
                   "max_allowed_pixel_count": 1, "max_frames_with_signal": 10})
    wait_for(lambda: detector.running() and connects(80), "the stand-in for the detector does not answer")
    yield broker
    broker.stop()


def connects(port):
    with socket.socket() as s:
        return s.connect_ex((HOST, port)) == 0


def collect(broker, detector, images, **settings):
    broker.api.start_post(dataset(file_prefix="run", beam_x_pxl=300, beam_y_pxl=250, images_per_trigger=len(images),
                                  image_time_us=1000, **settings))
    detector.send(images)
    broker.api.wait_till_done_post(timeout=30)
    return broker.work / "run_master.h5"


def test_images_and_their_analysis(broker, detector):
    broker.initialize()
    assert broker.api.detector_status_get().state == "Idle"
    selected = broker.api.config_select_detector_get().detectors[0]
    assert (selected.description, selected.width, selected.height) == ("Replayed detector", WIDTH, HEIGHT)

    broker.configure("azim_int", polarization_corr=False, solid_angle_corr=False, low_q_recip_a=0.5, high_q_recip_a=1.5,
                     q_spacing=0.125)
    broker.api.config_roi_put(jf.RoiDefinitions(
        box=jf.RoiBoxList(rois=[jf.RoiBox(name="box", min_x_pxl=90, max_x_pxl=120, min_y_pxl=50, max_y_pxl=65)]),
        circle=jf.RoiCircleList(rois=[jf.RoiCircle(name="circle", center_x_pxl=300, center_y_pxl=250, radius_pxl=12)]),
        azim=jf.RoiAzimList(rois=[jf.RoiAzimuthal(name="ring", q_min_recip_a=1, q_max_recip_a=1.5)])))
    broker.configure("spot_finding", photon_count_threshold=100)
    images = images_with_spots(4)
    master = collect(broker, detector, images)

    q = 4 * np.pi * np.sin(np.arctan(np.hypot(X - 300, Y - 250) * 0.075 / 100) / 2) * 12.4 / HC
    regions = {"box": (X >= 90) & (X <= 120) & (Y >= 50) & (Y <= 65),
               "circle": (X - 300) ** 2 + (Y - 250) ** 2 <= 144,
               "ring": (q >= 1) & (q < 1.5)}
    with h5py.File(master) as f:
        np.testing.assert_array_equal(f["/entry/data/data"][()], images)
        np.testing.assert_array_equal(f["/entry/image/pixel_sum"][()], images.sum(axis=(1, 2)))
        np.testing.assert_array_equal(f["/entry/image/max_value"][()], images.max(axis=(1, 2)))
        for name, region in regions.items():
            result, pixels = f[f"/entry/roi/{name}"], images[:, region].astype(float)
            assert result["npixel"][()].tolist() == [region.sum()] * 4, name
            np.testing.assert_array_equal(result["sum"][()], pixels.sum(axis=1), name)
            np.testing.assert_array_equal(result["sum_sq"][()], (pixels ** 2).sum(axis=1), name)
            np.testing.assert_array_equal(result["max"][()], pixels.max(axis=1), name)
            np.testing.assert_allclose(result["x"][()], (pixels * X[region]).sum(axis=1) / pixels.sum(axis=1), rtol=1e-5)
        bins = np.where((q >= 0.5) & (q < 1.5), (q - 0.5) // 0.125, -1)
        means = [[image[bins == i].mean() for i in range(8)] for image in images]
        np.testing.assert_allclose(f["/entry/azint/image"][:, 0], means, rtol=1e-3)
        for i in range(4):
            found = zip(f["/entry/MX/peakXPosRaw"][i], f["/entry/MX/peakYPosRaw"][i], f["/entry/MX/peakTotalIntensity"][i])
            found = sorted((round(float(x)), round(float(y))) for x, y, counts in found if counts)
            assert found == sorted(SPOTS[:10 + i])

    scan = broker.api.result_scan_get().images
    assert [image.pixel_sum for image in scan] == images.sum(axis=(1, 2)).tolist()
    assert [image.spots for image in scan] == [10, 11, 12, 13]
    plots = {plot.title: plot.y for plot in broker.api.preview_plot_get(type="roi_sum", binning=1).plot}
    for name, region in regions.items():
        assert plots[name] == images[:, region].sum(axis=1).tolist()
        raw = np.frombuffer(broker.api.preview_plot_bin_get(type="roi_sum", roi=name), np.float32)
        assert raw.tolist() == plots[name]


def test_without_spot_finding(broker, detector):
    broker.initialize()
    collect(broker, detector, images_with_spots(2), spot_finding=False)
    assert [image.spots for image in broker.api.result_scan_get().images] == [None, None]


@pytest.mark.parametrize("compression, told", [("bslz4", "bslz4"), ("bszstd", "experimental-bszstd"), ("none", "none"),
                                                ("bszstd_rle", "bslz4")])  # no detector has the last one
def test_detector_is_told_the_compression(broker, detector, compression, told):
    """The file has the compression the images came with, here bitshuffle/LZ4 whatever the detector was told."""
    broker.initialize()
    images = images_with_spots(2)
    broker.api.start_post(dataset(file_prefix="run", images_per_trigger=2, image_time_us=1000, compression=compression))
    assert detector.setting("compression") == told
    detector.send(images)
    broker.api.wait_till_done_post(timeout=30)
    with h5py.File(broker.work / "run_data_000001.h5") as f:
        data = f["/entry/data/data"]
        bitshuffle = data.id.get_create_plist().get_filter(0)
        assert (bitshuffle[0], bitshuffle[2][4]) == (32008, 2)  # 2: LZ4
        np.testing.assert_array_equal(data[()], images)


def test_dark_images_give_the_mask(broker, detector):
    """20 dark images; a pixel is bad if more than 5 of them have more than 3 counts."""
    broker.configure("dark_mask", number_of_frames=20, max_allowed_pixel_count=3, max_frames_with_signal=5)
    dark = np.zeros((20, HEIGHT, WIDTH), np.uint16)
    dark[:6, 100, 200] = 4  # bad
    dark[:5, 101, 200] = 4  # too seldom
    dark[:, 102, 200] = 3  # too few
    broker.api.initialize_post()
    detector.send(dark)
    broker.api.wait_till_done_post(timeout=20)
    assert broker.state() == "Idle"
    mask = np.frombuffer(broker.api.config_mask_get(), np.uint32).reshape(HEIGHT, WIDTH)
    assert np.argwhere(mask).tolist() == [[100, 200]]

    images = np.full((1, HEIGHT, WIDTH), 1, np.uint16)
    collect(broker, detector, images)
    assert broker.api.result_scan_get().images[0].pixel_sum == HEIGHT * WIDTH - 1


def test_error_and_the_way_out_of_it(broker, detector):
    """Dark images of another detector: the initialization fails, nothing can be started, the next one is good."""
    broker.configure("dark_mask", number_of_frames=20, max_allowed_pixel_count=3, max_frames_with_signal=5)
    dark = np.zeros((20, HEIGHT, WIDTH), np.uint16)
    broker.api.initialize_post()
    detector.send(dark, pixel_size_x=100e-6)
    answer = broker.raw("POST", "/wait_till_done?timeout=20")
    assert answer.status == 500 and "pixel size" in answer.json()["msg"]
    status = broker.api.status_get()
    assert (status.state, status.message_severity) == ("Error", "error")
    assert broker.raw("POST", "/start", dataset().to_dict()).status == 500
    assert broker.raw("POST", "/wait_until_running?timeout=0").status == 500

    broker.configure("dark_mask", number_of_frames=21)
    broker.api.initialize_post()
    detector.send(np.zeros((21, HEIGHT, WIDTH), np.uint16))
    broker.api.wait_till_done_post(timeout=20)
    assert broker.state() == "Idle"


def test_cancel_while_no_image_comes(broker, detector):
    broker.initialize()
    broker.api.start_post(dataset(images_per_trigger=10, image_time_us=1000))
    broker.api.cancel_post()
    broker.api.wait_till_done_post(timeout=20)
    assert broker.api.status_get().message == "Data collection cancelled"


@pytest.mark.parametrize("detector", [1], indirect=True)
def test_cancel_of_a_series_the_detector_then_ends(broker, detector):
    """A detector that is disarmed ends its stream with the end message, before it answers the command (here it takes
    a second to answer): the collection is a cancelled one, not one that lost images. Every image the detector took
    is there, so nothing is missing."""
    broker.initialize()
    broker.api.start_post(dataset(file_prefix="cut", images_per_trigger=10, image_time_us=1000))
    detector.send(images_with_spots(3), expected=10)
    wait_for(lambda: broker.api.statistics_data_collection_get().images_collected == 3, "the images do not arrive")

    def disarmed():
        wait_for(lambda: "disarm" in detector.commands(), "the detector is not disarmed")
        detector.end()

    detector_side = threading.Thread(target=disarmed)
    detector_side.start()
    broker.api.cancel_post()
    detector_side.join()
    broker.api.wait_till_done_post(timeout=20)
    assert broker.api.status_get().message == "Data collection cancelled"
    statistics = broker.api.statistics_data_collection_get()
    assert statistics.cancelled and statistics.images_collected == 3 and statistics.collection_efficiency == 1
    assert statistics.images_expected == 10
    with h5py.File(broker.work / "cut_master.h5") as f:
        assert len(f["/entry/data/data"]) == 3


def test_sigterm_in_a_series(broker, detector):
    """The broker is ended in the middle of a series: it cancels the collection first. The detector is disarmed, the
    file has the images that came and is closed, and the broker ends without an error."""
    broker.initialize()
    broker.api.start_post(dataset(file_prefix="ended", images_per_trigger=10, image_time_us=1000))
    detector.send(images_with_spots(3), expected=10)
    wait_for(lambda: broker.api.statistics_data_collection_get().images_collected == 3, "the images do not arrive")

    def disarmed():
        wait_for(lambda: "disarm" in detector.commands(), "the detector is not disarmed")
        detector.end()

    detector_side = threading.Thread(target=disarmed)
    detector_side.start()
    start = time.monotonic()
    assert broker.stop() == 0
    assert time.monotonic() - start < 5
    detector_side.join()
    assert detector.commands()[-1] == "disarm"
    assert not list(broker.work.glob("*.tmp"))
    with h5py.File(broker.work / "ended_master.h5") as f:
        assert len(f["/entry/data/data"]) == 3


def test_cancel_of_a_series_that_lost_images(broker, detector):
    """The detector sent images 0 to 499 of 1000 before the cancel, and 44 of them did not arrive: the collection is
    judged by the 500 images up to the last one that came, and says what is missing. With all 500 nothing is."""
    images = np.full((500, HEIGHT, WIDTH), 5, np.uint16)
    missing = set(range(100, 500, 9)[:44])
    broker.initialize()
    for lost in (missing, set()):
        broker.api.start_post(dataset(images_per_trigger=1000, image_time_us=1000, spot_finding=False))
        detector.send(images, expected=1000, missing=lost)
        wait_for(lambda: broker.api.statistics_data_collection_get().images_collected == 500 - len(lost),
                 "the images do not arrive", timeout=60)
        broker.api.cancel_post()
        detector.end()
        broker.api.wait_till_done_post(timeout=20)
        status = broker.api.status_get()
        statistics = broker.api.statistics_data_collection_get()
        assert statistics.cancelled and statistics.images_expected == 1000
        if lost:
            assert status.message == "Data collection cancelled; 44 of the 500 images taken are missing"
            assert status.message_severity == "warning"
            assert statistics.collection_efficiency == pytest.approx(456 / 500)
        else:
            assert status.message == "Data collection cancelled" and status.message_severity == "info"
            assert statistics.collection_efficiency == 1


def test_series_the_detector_ends_early(broker, detector):
    """A series that was not cancelled is judged by the images asked for: 3 of 10 and the end is 7 images missing."""
    broker.initialize()
    broker.api.start_post(dataset(images_per_trigger=10, image_time_us=1000))
    detector.send(images_with_spots(3), expected=10)
    detector.end()
    answer = broker.raw("POST", "/wait_till_done?timeout=20")
    assert answer.status == 500
    assert broker.api.status_get().message == "Missing packets in data collection; reduce frame rate"
    statistics = broker.api.statistics_data_collection_get()
    assert not statistics.cancelled and statistics.collection_efficiency == pytest.approx(0.3)


def test_status_does_not_wait_for_the_detector(broker, detector):
    """A detector that takes the connection and never answers: the broker says so, and as fast as anything else."""
    broker.initialize()
    detector.process.send_signal(signal.SIGSTOP)
    try:
        wait_for(lambda: broker.api.detector_status_get().state == "Not connected", "the detector still has a state")
        start = time.monotonic()
        for _ in range(5):
            assert broker.api.statistics_get().detector.state == "Not connected"
            assert broker.api.detector_status_get().state == "Not connected"
        assert time.monotonic() - start < 1
    finally:
        detector.process.send_signal(signal.SIGCONT)
    wait_for(lambda: broker.api.detector_status_get().state == "Idle", "the detector is not seen again")


def test_internally_triggered_series(broker, detector):
    """The detector answers the trigger only when the images are taken, here after 20 s, and so does the broker. All
    else is answered meanwhile, and a cancel ends the series and the trigger."""
    broker.initialize()
    broker.configure("detector", timing="auto")
    broker.api.start_post(dataset(images_per_trigger=20000, image_time_us=1000))
    detector.send(images_with_spots(1)[:0], expected=20000)  # the start message comes with the arm
    wait_for(lambda: broker.api.detector_status_get().state == "Waiting", "the detector is not armed")
    trigger = threading.Thread(target=broker.api.trigger_post)
    trigger.start()
    wait_for(lambda: broker.api.detector_status_get().state == "Busy", "the detector does not take images")
    assert broker.state() == "Measuring"

    start = time.monotonic()
    broker.api.cancel_post()
    detector.end()
    trigger.join()
    broker.api.wait_till_done_post(timeout=20)
    assert time.monotonic() - start < 5
    assert broker.api.status_get().message == "Data collection cancelled"
    assert detector.commands()[-3:] == ["arm", "trigger", "disarm"]
    wait_for(lambda: broker.api.detector_status_get().state == "Idle", "the detector is not idle")


def test_detector_left_in_a_series(broker, detector):
    """A detector left armed, in the middle of a series, as by a program that ended: the initialization disarms it."""
    detector.command("arm")
    broker.initialize()
    assert detector.commands() == ["arm", "disarm"]
    collect(broker, detector, images_with_spots(2))
    assert len(broker.api.result_scan_get().images) == 2


def test_detector_that_stops_answering_in_a_series(broker, detector):
    """The cancel is answered although the detector does not answer it, the broker is in error, and once the detector
    is back it needs only a new initialization."""
    broker.initialize()
    broker.api.start_post(dataset(images_per_trigger=20000, image_time_us=1000))
    detector.process.send_signal(signal.SIGSTOP)
    try:
        start = time.monotonic()
        broker.api.cancel_post()
        assert time.monotonic() - start < 8
        assert broker.raw("POST", "/wait_till_done?timeout=20").status == 500
        assert time.monotonic() - start < 12
        assert broker.state() == "Error"
    finally:
        detector.process.send_signal(signal.SIGCONT)
    broker.initialize()
    collect(broker, detector, images_with_spots(2))
    assert len(broker.api.result_scan_get().images) == 2


def detector_back(detector, tmp_path):
    """The detector is switched on again: the same address, a new process."""
    detector.stop()
    detector = Detector(tmp_path)
    wait_for(lambda: detector.running() and connects(80), "the stand-in for the detector does not answer")
    return detector


def test_detector_lost_before_the_start(broker, detector, tmp_path):
    """A detector that is switched off while the broker is idle: the start fails, the broker says why and is in Error -
    and with the detector back, an initialization is all it takes to collect again."""
    broker.initialize()
    detector.kill()
    answer = broker.raw("POST", "/start", dataset(images_per_trigger=2, image_time_us=1000).to_dict())
    assert answer.status == 500 and "not connected" in answer.json()["msg"]
    status = broker.api.status_get()
    assert (status.state, status.message_severity) == ("Error", "error")
    assert "Detector failed to start" in status.message and "could not be stopped" in status.message

    detector = detector_back(detector, tmp_path)
    try:
        broker.initialize()
        with h5py.File(collect(broker, detector, images_with_spots(2))) as f:
            assert len(f["/entry/data/data"]) == 2
    finally:
        detector.stop()


def test_detector_lost_during_a_collection(broker, detector, tmp_path):
    """A detector that is switched off in the middle of a series: the images stop, the collection is cancelled, and
    as the detector could not be told to stop, the broker is in Error and not ready for the next collection. With the
    detector back, an initialization is all it takes."""
    broker.initialize()
    broker.api.start_post(dataset(file_prefix="lost", images_per_trigger=10, image_time_us=1000))
    detector.send(images_with_spots(3), expected=10)
    wait_for(lambda: broker.api.statistics_data_collection_get().images_collected == 3, "the images do not arrive")
    detector.kill()
    broker.api.cancel_post()
    answer = broker.raw("POST", "/wait_till_done?timeout=20")
    assert answer.status == 500 and "Detector could not be stopped" in answer.json()["msg"]
    assert broker.state() == "Error"

    detector = detector_back(detector, tmp_path)
    try:
        broker.initialize()
        with h5py.File(collect(broker, detector, images_with_spots(2))) as f:
            assert len(f["/entry/data/data"]) == 2
    finally:
        detector.stop()


def test_detector_off_at_the_initialization(broker, detector, tmp_path):
    """A detector that is off when the broker is initialized: the broker says why and is in Error, a start is refused -
    and with the detector on, an initialization is all it takes to collect."""
    detector.kill()
    broker.api.initialize_post()
    answer = broker.raw("POST", "/wait_till_done?timeout=20")
    assert answer.status == 500 and "not connected" in answer.json()["msg"]
    assert broker.state() == "Error"
    assert broker.raw("POST", "/start", dataset(images_per_trigger=2, image_time_us=1000).to_dict()).status == 500
    assert broker.state() == "Error"

    detector = detector_back(detector, tmp_path)
    try:
        broker.initialize()
        with h5py.File(collect(broker, detector, images_with_spots(2))) as f:
            assert len(f["/entry/data/data"]) == 2
    finally:
        detector.stop()


def test_detector_that_stops_answering_before_the_start(broker, detector):
    """A detector that takes the connection and never answers: the start fails within seconds and the broker is in
    Error. Once the detector answers again, an initialization is all it takes to collect."""
    broker.initialize()
    detector.process.send_signal(signal.SIGSTOP)
    try:
        start = time.monotonic()
        answer = broker.raw("POST", "/start", dataset(images_per_trigger=2, image_time_us=1000).to_dict())
        assert time.monotonic() - start < 10
        assert answer.status == 500 and "not connected" in answer.json()["msg"]
        assert broker.state() == "Error"
    finally:
        detector.process.send_signal(signal.SIGCONT)
    broker.initialize()
    collect(broker, detector, images_with_spots(2))
    assert len(broker.api.result_scan_get().images) == 2
