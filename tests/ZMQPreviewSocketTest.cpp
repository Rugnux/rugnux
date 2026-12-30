// SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <thread>

#include <catch2/catch_all.hpp>

#include "../preview/ZMQPreviewSocket.h"

TEST_CASE("ZMQPreviewSocket","[ZeroMQ]") {
    ZMQPreviewSocket preview_socket("ipc://*");

    ZMQSocket sub_socket(ZMQSocketType::Sub);
    sub_socket.Connect(preview_socket.GetAddress());
    sub_socket.SubscribeAll();
    sub_socket.ReceiveTimeout(std::chrono::seconds(2));

    // ensure sub socket is properly connected
    std::this_thread::sleep_for(std::chrono::seconds(2));

    std::vector<uint8_t> vec(256);
    for (int i = 0; i < vec.size(); i++)
        vec[i] = (i * 7 + 13) % 256;

    preview_socket.SendImage(vec.data(), vec.size());
    preview_socket.SendImage(vec.data(), vec.size());
    ZMQMessage msg1;
    REQUIRE(sub_socket.Receive(msg1, true));
    REQUIRE(msg1.size() == vec.size());
    REQUIRE(memcmp(msg1.data(), vec.data(), vec.size()) == 0);
    REQUIRE(!sub_socket.Receive(msg1, true));
}

TEST_CASE("ZMQPreviewSocket_SettingsStayTogether","[ZeroMQ]") {
    ZMQPreviewSocket preview_socket("ipc://*");
    const ZMQPreviewSettings on{.enabled = true, .period = std::chrono::milliseconds(250)};
    const ZMQPreviewSettings off{.enabled = false, .period = std::chrono::milliseconds(5000)};
    preview_socket.ImportSettings(on);

    auto import = [&](const ZMQPreviewSettings &settings) {
        for (int i = 0; i < 100000; i++)
            preview_socket.ImportSettings(settings);
    };
    std::thread t1(import, on), t2(import, off);

    int mixed = 0;
    for (int i = 0; i < 100000; i++) {
        const auto settings = preview_socket.GetSettings();
        if (settings.period != (settings.enabled ? on.period : off.period))
            mixed++;
    }
    t1.join();
    t2.join();
    CHECK(mixed == 0);
}
