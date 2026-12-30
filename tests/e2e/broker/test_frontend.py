# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
"""The web frontend in a browser without a screen, on a real broker: every page opens without an error, a collection
shows on it, and a setting changed on it reaches the broker. Only with JFJOCH_FRONTEND, the directory of the built
frontend. A failed test leaves page.png in its directory."""

import os

import pytest
from playwright.sync_api import expect, sync_playwright

from images import random_module_images

FRONTEND = os.environ.get("JFJOCH_FRONTEND")
pytestmark = pytest.mark.skipif(not FRONTEND, reason="JFJOCH_FRONTEND is not set")


@pytest.fixture(scope="module")
def browser():
    with sync_playwright() as playwright:
        browser = playwright.chromium.launch()
        yield browser
        browser.close()


@pytest.fixture
def frontend(start_broker, browser, tmp_path):
    """The broker, and its page in the browser. What the page reports as an error fails the test."""
    broker = start_broker(frontend_directory=FRONTEND)
    page = browser.new_page(viewport={"width": 1600, "height": 1200})
    page.set_default_timeout(15000)
    errors = []
    page.on("pageerror", lambda error: errors.append(f"exception: {error}"))
    page.on("console", lambda message: errors.append(f"console: {message.text}") if message.type == "error" else None)
    page.on("response", lambda r: errors.append(f"{r.status} {r.request.method} {r.url}") if r.status >= 400 else None)
    page.goto(broker.url + "/frontend/")
    expect(page.get_by_text("Idle", exact=True)).to_be_visible()
    yield broker, page, errors
    page.screenshot(path=tmp_path / "page.png")
    page.close()
    assert errors == []


def collect(broker):
    broker.upload(random_module_images(4, 2))
    broker.collect(file_prefix="shown_on_the_page", images_per_trigger=20)


def open_page(page, name):
    page.get_by_role("button", name=name, exact=True).click()


def test_every_page_opens(frontend):
    broker, page, errors = frontend
    collect(broker)  # without an image the preview is a 404
    main = page.get_by_role("main")
    names = page.locator(".MuiDrawer-root").get_by_role("button").all_inner_texts()
    assert len(names) >= 15 and names[0] == "Dashboard"
    shown = set()
    for name in names:
        if page.get_by_role("button", name=name, exact=True).is_disabled():
            continue  # of the detector or the card in use
        open_page(page, name)
        page.wait_for_timeout(500)  # an error comes when the page is drawn, or with its first answer
        for frame in main.locator("iframe").all():
            expect(frame.content_frame.locator("h1").first).to_be_visible()
            errors[:] = [error for error in errors if "Content Security Policy" not in error]  # Redoc's logo
        shown.add(main.inner_html())
    assert len(shown) >= 15


def test_a_collection_is_shown(frontend):
    broker, page, _ = frontend
    main = page.get_by_role("main")
    expect(main.get_by_role("row", name="File prefix")).not_to_contain_text("shown_on_the_page")
    collect(broker)
    expect(main.get_by_role("row", name="File prefix")).to_contain_text("shown_on_the_page")
    expect(main.get_by_role("row", name="Images collected")).to_contain_text("20")
    # The mock card computes nothing, so most plots stay empty
    main.get_by_role("combobox").filter(has_text="Background estimate").click()
    page.get_by_role("option", name="Compression ratio").click()
    expect(main.locator(".js-plotly-plot .scatterlayer .trace").first).to_be_visible()
    open_page(page, "Live preview")
    image = main.locator("img").first
    expect(image).to_be_visible()
    assert image.evaluate("image => image.decode().then(() => image.naturalWidth)") > 1000


def test_a_setting_reaches_the_broker(frontend):
    broker, page, _ = frontend
    open_page(page, "Output")
    page.get_by_label("Instrument name").fill("Set in the browser")
    panel = page.locator(".MuiPaper-root").filter(has_text="Source and instrument metadata")
    panel.get_by_role("button", name="Upload").click()
    expect(page.get_by_text("Ok!")).to_be_visible()
    assert broker.api.config_instrument_get().instrument_name == "Set in the browser"

    # And the other way: what another client sets shows on the page
    broker.configure("instrument", instrument_name="Set by a client")
    expect(page.get_by_label("Instrument name")).to_have_value("Set by a client")


def test_the_api_reference_needs_no_internet(frontend):
    broker, page, errors = frontend
    requests = []
    page.on("request", lambda request: requests.append(request))
    page.goto(broker.url + "/frontend/openapi.html")
    page.get_by_role("link", name="post /pedestal").click()
    expect(page.get_by_role("heading", name="Collect dark current for the detector")).to_be_visible()
    page.wait_for_timeout(3000)  # Redoc's report to its maker, if it is not switched off, comes later
    # What the Content-Security-Policy of the page stops never leaves the browser: the logo of Redoc
    outside = [r for r in requests if not r.url.startswith((broker.url, "data:", "blob:"))]
    assert [r.url for r in outside if r.failure != "csp"] == []
    errors[:] = [error for error in errors if "Content Security Policy" not in error]
