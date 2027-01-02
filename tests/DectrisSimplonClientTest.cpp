// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <catch2/catch_all.hpp>
#include <httplib.h>
#include <base64/Base64.h>
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "../detector_control/DectrisDetectorWrapper.h"

// A minimal SIMPLON server: the detector state and error list, a disarm command that fails and an
// arm command that takes 2 s.
TEST_CASE("DectrisSimplonClient_MockServer", "[detector]") {
    httplib::Server server;
    std::mutex m;
    std::set<int> client_ports;
    std::string state = "idle";

    server.Get("/detector/api/1.8.0/status/state", [&](const httplib::Request &req, httplib::Response &res) {
        std::lock_guard lg(m);
        client_ports.insert(req.remote_port);
        if (state == "unavailable") {
            res.status = 503;
            res.set_content("DCU busy", "text/plain");
        } else
            res.set_content(nlohmann::json{{"value", state}}.dump(), "application/json");
    });
    server.Get("/detector/api/1.8.0/status/error", [&](const httplib::Request &, httplib::Response &res) {
        res.set_content(nlohmann::json{{"value", {"overheating"}}}.dump(), "application/json");
    });
    server.Post("/detector/api/1.8.0/command/disarm", [&](const httplib::Request &, httplib::Response &res) {
        res.status = 500;
        res.set_content("disarm refused", "text/plain");
    });

    std::atomic<bool> arm_running = false;
    server.Post("/detector/api/1.8.0/command/arm", [&](const httplib::Request &, httplib::Response &res) {
        arm_running = true;
        std::this_thread::sleep_for(std::chrono::seconds(2));
        res.set_content("", "text/plain");
    });

    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    struct ServerThread {
        httplib::Server &server;
        std::thread thread;
        explicit ServerThread(httplib::Server &s) : server(s), thread([&s] { s.listen_after_bind(); }) {}
        ~ServerThread() { server.stop(); thread.join(); }
    } server_thread(server);
    server.wait_until_ready();

    DectrisSimplonClient client("127.0.0.1", port);

    // Repeated polling reuses one connection instead of opening a new one per request
    for (int i = 0; i < 10; i++)
        REQUIRE(client.GetState() == SimplonState::Idle);
    CHECK(client_ports.size() == 1);

    CHECK(client.GetErrorStatus() == R"(["overheating"])");

    // A long command does not hold up status polls
    std::thread arm([&client] { client.Arm(); });
    while (!arm_running)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto t0 = std::chrono::steady_clock::now();
    CHECK(client.GetState() == SimplonState::Idle);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
    arm.join();

    // Failures carry the HTTP status and the body the DCU sent
    {
        std::lock_guard lg(m);
        state = "unavailable";
    }
    REQUIRE_THROWS_WITH(client.GetState(), Catch::Matchers::ContainsSubstring("HTTP503")
                                           && Catch::Matchers::ContainsSubstring("DCU busy"));
    REQUIRE_THROWS_WITH(client.EndAcquisitionFinished(), Catch::Matchers::ContainsSubstring("HTTP500")
                                                         && Catch::Matchers::ContainsSubstring("disarm refused"));
}


namespace {
    using namespace std::chrono_literals;

    // A stand-in for the SIMPLON interface of a detector, with what the control of a detector has to
    // cope with:
    // - the configuration is kept; a value outside the allowed values of its key is refused, and the
    //   detector accepts a write in any state
    // - arm makes the state ready with the internal trigger, and acquire with an external one, where
    //   the series ends by itself after the time of its images
    // - trigger is refused unless armed with the internal trigger and not triggered yet; it is
    //   answered when the images are taken or the detector is disarmed, and the state is idle then
    // - disarm is accepted in any state and makes it idle
    // - a read of the state waits for a configuration write to end
    // A test can make a request take time (takes), or all of them stay without an answer (answers):
    // such a request has no effect, also when the detector answers again.
    struct FakeDetector {
        httplib::Server server;
        std::mutex m;
        std::condition_variable cv;
        std::mutex write_mutex;
        nlohmann::json config;
        std::string state = "idle";
        bool armed = false, triggered = false, answers = true;
        std::chrono::steady_clock::time_point series_end;
        std::map<std::string, std::chrono::milliseconds> takes; // by key or command
        std::vector<std::pair<std::string, nlohmann::json>> writes;
        std::vector<std::string> commands;
        int config_reads = 0;
        std::thread thread;
        int port;

        // Called with m locked; false if the request is not to be carried out
        bool Wait(std::unique_lock<std::mutex> &ul, const std::string &key) {
            if (!answers) {
                cv.wait(ul, [this] { return answers; });
                return false;
            }
            const auto time = takes.contains(key) ? takes[key] : 0ms;
            ul.unlock();
            std::this_thread::sleep_for(time);
            ul.lock();
            return true;
        }

        std::chrono::milliseconds SeriesTime() {
            return std::chrono::milliseconds(std::lround(
                config["nimages"]["value"].get<double>() * config["frame_time"]["value"].get<double>() * 1e3));
        }

        explicit FakeDetector(nlohmann::json in_config) : config(std::move(in_config)) {
            server.Get(R"(/detector/api/1.8.0/config/(.+))", [this](const httplib::Request &req, httplib::Response &res) {
                std::unique_lock ul(m);
                const std::string key = req.matches[1];
                config_reads++;
                if (!Wait(ul, key))
                    return;
                if (config.contains(key))
                    res.set_content(config[key].dump(), "application/json");
                else
                    res.status = 404;
            });
            server.Post(R"(/(detector|stream|filewriter|monitor)/api/1.8.0/config/(.+))",
                        [this](const httplib::Request &req, httplib::Response &res) {
                std::lock_guard write_lg(write_mutex);
                std::unique_lock ul(m);
                if (!Wait(ul, req.matches[2]))
                    return;
                const std::string key = (req.matches[1] == "detector" ? "" : std::string(req.matches[1]) + "/")
                                        + std::string(req.matches[2]);
                auto value = nlohmann::json::parse(req.body)["value"];
                if (config.contains(key) && config[key].contains("allowed_values")) {
                    const auto &allowed = config[key]["allowed_values"];
                    if (std::find(allowed.begin(), allowed.end(), value) == allowed.end()) {
                        res.status = 400;
                        res.set_content(key + " " + value.dump() + " not allowed", "text/plain");
                        return;
                    }
                }
                config[key]["value"] = value;
                writes.emplace_back(key, value);
                res.set_content("[]", "application/json");
            });
            server.Get("/detector/api/1.8.0/status/state", [this](const httplib::Request &, httplib::Response &res) {
                { std::lock_guard write_lg(write_mutex); }
                std::unique_lock ul(m);
                if (!Wait(ul, "state"))
                    return;
                if ((state == "acquire") && !triggered && (std::chrono::steady_clock::now() >= series_end))
                    state = "idle";
                res.set_content(nlohmann::json{{"value", state}}.dump(), "application/json");
            });
            server.Get("/detector/api/1.8.0/status/error", [this](const httplib::Request &, httplib::Response &res) {
                std::unique_lock ul(m);
                if (!Wait(ul, "error"))
                    return;
                res.set_content(R"({"value":[]})", "application/json");
            });
            server.Post(R"(/detector/api/1.8.0/command/(.+))", [this](const httplib::Request &req, httplib::Response &res) {
                std::unique_lock ul(m);
                const std::string command = req.matches[1];
                if (!Wait(ul, command))
                    return;
                commands.push_back(command);
                res.set_content("{}", "application/json");
                const bool internal = (config["trigger_mode"]["value"] == "ints");
                if (command == "initialize")
                    state = "idle";
                else if (command == "arm") {
                    armed = true;
                    triggered = false;
                    state = internal ? "ready" : "acquire";
                    series_end = std::chrono::steady_clock::now() + SeriesTime();
                } else if (command == "disarm") {
                    armed = false;
                    state = "idle";
                    cv.notify_all();
                } else if (command == "trigger") {
                    if (!armed || triggered || !internal) {
                        res.status = 500;
                        res.set_content("could not send trigger", "text/plain");
                        return;
                    }
                    triggered = true;
                    state = "acquire";
                    cv.wait_for(ul, SeriesTime(), [this] { return !armed; });
                    triggered = false;
                    state = "idle";
                }
            });
            port = server.bind_to_any_port("127.0.0.1");
            thread = std::thread([this] { server.listen_after_bind(); });
            server.wait_until_ready();
        }

        ~FakeDetector() {
            Set([this] { answers = true; armed = false; });
            server.stop();
            thread.join();
        }

        // Changes what the detector is or does, from the test
        void Set(const std::function<void()> &change) {
            {
                std::lock_guard lg(m);
                change();
            }
            cv.notify_all();
        }

        int ConfigReads() {
            std::lock_guard lg(m);
            return config_reads;
        }

        bool Armed() {
            std::lock_guard lg(m);
            return armed;
        }

        std::vector<std::string> Commands() {
            std::lock_guard lg(m);
            return commands;
        }

        nlohmann::json Written(const std::string &key) {
            std::lock_guard lg(m);
            nlohmann::json ret;
            for (const auto &[k, v]: writes)
                if (k == key)
                    ret = v;
            return ret;
        }
    };

    nlohmann::json SimplonDetectorConfig() {
        return {
            {"counting_mode", {{"value", "normal"}, {"allowed_values", {"normal", "retrigger"}}}},
            {"trigger_mode", {{"value", "ints"}, {"allowed_values", {"exte", "extg", "exts", "inte", "ints"}}}},
            {"photon_energy", {{"value", 8000.0}}},
            {"threshold_energy", {{"value", 4000.0}}},
            {"trigger_start_delay", {{"value", 0.0}}},
            {"roi_mode", {{"value", "disabled"}, {"allowed_values", {"disabled"}}}},
            {"compression", {{"value", "lz4"}, {"allowed_values", {"lz4", "bslz4", "none"}}}},
            {"description", {{"value", "Test detector"}}},
            {"detector_number", {{"value", "T-1"}}},
            {"x_pixel_size", {{"value", 75e-6}}},
            {"sensor_material", {{"value", "Si"}}},
            {"sensor_thickness", {{"value", 450e-6}}},
            {"bit_depth_image", {{"value", 32}}},
            {"frame_time", {{"value", 1.0}, {"min", 0.001}}},
            {"count_time", {{"value", 1.0}, {"min", 0.0001}}},
            {"detector_readout_time", {{"value", 1e-7}}},
            {"x_pixels_in_detector", {{"value", 1028}}},
            {"y_pixels_in_detector", {{"value", 1062}}},
            {"nimages", {{"value", 1}}},
            {"ntrigger", {{"value", 1}}},
            {"software_version", {{"value", "1.8.0-test"}}}
        };
    }
}

TEST_CASE("DectrisSimplonClient_CountingMode", "[detector]") {
    DiffractionExperiment experiment(DetDECTRIS(1028, 1062, "Test", "127.0.0.1"));

    {
        FakeDetector detector(SimplonDetectorConfig());
        DectrisSimplonClient client("127.0.0.1", detector.port);
        REQUIRE_NOTHROW(client.ConfigureDetector(experiment));
        CHECK(detector.Written("counting_mode") == "retrigger");
    }
    {
        // A detector without the retrigger mode
        auto config = SimplonDetectorConfig();
        config["counting_mode"]["allowed_values"] = {"normal"};
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        REQUIRE_NOTHROW(client.ConfigureDetector(experiment));
        CHECK(detector.Written("counting_mode") == "normal");
    }
}

// The detector sends the compression of the collection if it offers it, and bslz4 if not
TEST_CASE("DectrisSimplonClient_Compression", "[detector]") {
    auto config = SimplonDetectorConfig(); // left with a compression the receiver does not read

    SECTION("bitshuffle/LZ4") {
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.SetCompression(CompressionAlgorithm::BSHUF_LZ4));
        CHECK(detector.Written("compression") == "bslz4");
    }
    SECTION("No compression") {
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.SetCompression(CompressionAlgorithm::NO_COMPRESSION));
        CHECK(detector.Written("compression") == "none");
    }
    SECTION("bitshuffle/Zstandard, not offered") {
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK_FALSE(client.SetCompression(CompressionAlgorithm::BSHUF_ZSTD));
        CHECK(detector.Written("compression") == "bslz4");
    }
    SECTION("bitshuffle/Zstandard, offered as experimental") {
        config["compression"]["allowed_values"] = {"lz4", "bslz4", "none", "experimental-trpx", "experimental-bszstd"};
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.SetCompression(CompressionAlgorithm::BSHUF_ZSTD));
        CHECK(detector.Written("compression") == "experimental-bszstd");
        // The detector has no Zstandard with run-length encoding
        CHECK_FALSE(client.SetCompression(CompressionAlgorithm::BSHUF_ZSTD_RLE));
        CHECK(detector.Written("compression") == "bslz4");
    }
    SECTION("bitshuffle/Zstandard, offered") {
        config["compression"]["allowed_values"] = {"lz4", "bslz4", "none", "bszstd", "experimental-bszstd"};
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.SetCompression(CompressionAlgorithm::BSHUF_ZSTD));
        CHECK(detector.Written("compression") == "bszstd");
    }
    SECTION("A detector that does not say what it offers") {
        config["compression"].erase("allowed_values");
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.SetCompression(CompressionAlgorithm::BSHUF_LZ4));
        CHECK_FALSE(client.SetCompression(CompressionAlgorithm::NO_COMPRESSION));
        CHECK(detector.Written("compression") == "bslz4");
    }
}

TEST_CASE("DectrisSimplonClient_Initialize", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    DectrisSimplonClient client("127.0.0.1", detector.port);
    DetectorSetup setup = DetDECTRIS(1, 1, "Test", "127.0.0.1");
    REQUIRE_NOTHROW(client.InitializeDetector(setup));

    CHECK(detector.Written("stream/format") == "cbor");
    CHECK(detector.Written("stream/mode") == "enabled");
    CHECK(detector.Written("filewriter/mode") == "disabled");
    CHECK(detector.Written("monitor/mode") == "disabled");
    CHECK(setup.GetGeometry().GetWidth(true) == 1028);
    CHECK(setup.GetGeometry().GetHeight(true) == 1062);
}

// The trigger of an internally triggered series is answered when the series ends, or when it is disarmed
TEST_CASE("DectrisSimplonClient_DisarmDuringTrigger", "[detector]") {
    httplib::Server server;
    std::atomic<bool> trigger_running = false, disarmed = false;

    server.Post("/detector/api/1.8.0/command/trigger", [&](const httplib::Request &, httplib::Response &res) {
        trigger_running = true;
        for (int i = 0; (i < 5000) && !disarmed; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        res.set_content("{}", "application/json");
    });
    server.Post("/detector/api/1.8.0/command/disarm", [&](const httplib::Request &, httplib::Response &res) {
        disarmed = true;
        res.set_content("{}", "application/json");
    });

    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread server_thread([&server] { server.listen_after_bind(); });
    server.wait_until_ready();

    {
        DectrisSimplonClient client("127.0.0.1", port);
        std::thread trigger([&client] { client.TriggerAcquisition(std::chrono::seconds(10)); });
        while (!trigger_running)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));

        auto t0 = std::chrono::steady_clock::now();
        client.EndAcquisitionFinished();
        trigger.join();
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
    }
    server.stop();
    server_thread.join();
}

TEST_CASE("DectrisSimplonClient_PixelMask_ROI", "[detector]") {
    // The mask of the whole detector, 4 x 6 pixels, each pixel with a value of its own
    std::vector<uint32_t> whole(4 * 6);
    for (size_t i = 0; i < whole.size(); i++)
        whole[i] = i;
    auto config = SimplonDetectorConfig();
    config["pixel_mask"] = {{"value", {
        {"shape", {4, 6}},
        {"data", macaron::Encode(std::string(reinterpret_cast<const char *>(whole.data()), whole.size() * sizeof(uint32_t)))}
    }}};

    {
        config["x_pixels_in_detector"]["value"] = 6;
        config["y_pixels_in_detector"]["value"] = 4;
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.GetPixelMask() == whole);
    }
    {
        // ROI of 2 x 2 pixels: the images are the centre of the detector, the mask is still the whole one
        config["x_pixels_in_detector"]["value"] = 2;
        config["y_pixels_in_detector"]["value"] = 2;
        FakeDetector detector(config);
        DectrisSimplonClient client("127.0.0.1", detector.port);
        CHECK(client.GetPixelMask() == std::vector<uint32_t>{8, 9, 14, 15});
    }
}

namespace {
    DiffractionExperiment DectrisExperiment(DetectorTiming timing, int64_t images) {
        DiffractionExperiment experiment(DetDECTRIS(1028, 1062, "Test", "127.0.0.1"));
        experiment.ImportDetectorSettings(DetectorSettings().Timing(timing).FrameTime(10ms).EigerThreshold_keV(4.0));
        experiment.IncidentEnergy_keV(8.0).ImagesPerTrigger(images);
        return experiment;
    }

    std::chrono::milliseconds Since(std::chrono::steady_clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    }

    template<class F>
    std::chrono::milliseconds TimeOf(F &&f) {
        const auto start = std::chrono::steady_clock::now();
        f();
        return Since(start);
    }

    // What a call made in another thread threw; the macros of the tests are for one thread only
    template<class F>
    std::string ErrorOf(F &&f) {
        try {
            f();
        } catch (const std::exception &e) {
            return e.what();
        }
        return "";
    }

    bool WaitForState(const DectrisDetectorWrapper &wrapper, DetectorState state, std::chrono::milliseconds timeout) {
        const auto start = std::chrono::steady_clock::now();
        while (wrapper.GetState() != state) {
            if (Since(start) > timeout)
                return false;
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }
}

TEST_CASE("DectrisDetectorWrapper_Series", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    DectrisDetectorWrapper wrapper(detector.port);
    CHECK(wrapper.GetState() == DetectorState::NOT_CONNECTED);

    auto experiment = DectrisExperiment(DetectorTiming::Trigger, 30);
    REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
    CHECK(wrapper.GetState() == DetectorState::IDLE);
    CHECK(wrapper.GetStatus().detector_server_version == "1.8.0-test");
    CHECK(experiment.GetDetectorSetup().GetGeometry().GetWidth(true) == 1028);

    SECTION("External trigger: the series ends by itself") {
        REQUIRE_NOTHROW(wrapper.Configure(experiment));
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        CHECK(wrapper.GetState() == DetectorState::BUSY); // at once: Start has read the state
        CHECK(detector.Written("compression") == "bslz4");
        REQUIRE_THROWS(wrapper.Trigger());
        CHECK(WaitForState(wrapper, DetectorState::IDLE, 1s));
        REQUIRE_NOTHROW(wrapper.Stop());
    }
    SECTION("Internal trigger") {
        experiment.ImportDetectorSettings(experiment.GetDetectorSettings().Timing(DetectorTiming::Auto));
        REQUIRE_NOTHROW(wrapper.Configure(experiment));
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        CHECK(wrapper.GetState() == DetectorState::WAITING);
        std::this_thread::sleep_for(300ms);
        CHECK(wrapper.GetState() == DetectorState::WAITING);
        REQUIRE_NOTHROW(wrapper.Trigger());
        CHECK(WaitForState(wrapper, DetectorState::IDLE, 1s));
        REQUIRE_NOTHROW(wrapper.Stop());
        CHECK_FALSE(detector.Armed());
    }
}

// A threshold change takes the detector 1.5 s here, and the detector does not answer a read of its
// state meanwhile: the read of the snapshot thread gets no answer within its deadline.
TEST_CASE("DectrisDetectorWrapper_FastCallsDuringConfigure", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    DectrisDetectorWrapper wrapper(detector.port);
    auto experiment = DectrisExperiment(DetectorTiming::Trigger, 30);
    REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));

    experiment.ImportDetectorSettings(experiment.GetDetectorSettings().EigerThreshold_keV(5.0));
    detector.Set([&] { detector.takes["threshold_energy"] = 1500ms; });

    std::chrono::milliseconds configure_time{}, deactivate_time{};
    const auto start = std::chrono::steady_clock::now();
    std::thread configure([&] { wrapper.Configure(experiment); configure_time = Since(start); });
    std::this_thread::sleep_for(50ms);
    // A second slow call waits for the first
    std::thread deactivate([&] { wrapper.Deactivate(); deactivate_time = Since(start); });

    std::chrono::milliseconds slowest_state{}, slowest_stop{}, slowest_errors{};
    std::set<DetectorState> states;
    while (Since(start) < 1400ms) {
        slowest_state = std::max(slowest_state, TimeOf([&] { states.insert(wrapper.GetStatus().detector_state); }));
        slowest_stop = std::max(slowest_stop, TimeOf([&] { wrapper.Stop(); }));
        slowest_errors = std::max(slowest_errors, TimeOf([&] { wrapper.GetErrorDescription(); }));
        std::this_thread::sleep_for(20ms);
    }
    configure.join();
    deactivate.join();

    CHECK(slowest_state < 20ms);
    CHECK(slowest_stop < 200ms);
    CHECK(slowest_errors < 200ms);
    CHECK(states == std::set<DetectorState>{DetectorState::IDLE});
    CHECK(configure_time >= 1500ms);
    CHECK(deactivate_time >= configure_time);
    CHECK(detector.Written("threshold_energy") == 5000.0);
    CHECK(wrapper.GetState() == DetectorState::IDLE);
}

TEST_CASE("DectrisDetectorWrapper_FastCallsDuringTrigger", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    DectrisDetectorWrapper wrapper(detector.port);
    auto experiment = DectrisExperiment(DetectorTiming::Auto, 500); // 5 s
    REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
    REQUIRE_NOTHROW(wrapper.Configure(experiment));
    REQUIRE_NOTHROW(wrapper.Start(experiment));

    // The detector answers the trigger when the series is over, and Trigger() returns then
    std::chrono::milliseconds trigger_time{};
    std::thread trigger([&] { trigger_time = TimeOf([&] { wrapper.Trigger(); }); });
    CHECK(WaitForState(wrapper, DetectorState::BUSY, 500ms));

    CHECK(TimeOf([&] { CHECK_THROWS_WITH(wrapper.Trigger(), Catch::Matchers::ContainsSubstring("last trigger")); }) < 100ms);
    CHECK(TimeOf([&] { wrapper.GetStatus(); }) < 20ms);
    CHECK(TimeOf([&] { wrapper.GetErrorDescription(); }) < 100ms);
    // A slow call is refused by the state of the detector, not kept waiting for the trigger
    CHECK(TimeOf([&] { CHECK_THROWS_WITH(wrapper.Configure(experiment), Catch::Matchers::ContainsSubstring("busy")); }) < 100ms);

    // Stop ends the series, and the wait of Trigger() with it
    CHECK(TimeOf([&] { wrapper.Stop(); trigger.join(); }) < 100ms);
    CHECK(trigger_time < 1500ms);
    CHECK(WaitForState(wrapper, DetectorState::IDLE, 300ms));
    CHECK_FALSE(detector.Armed());

    // A series to its end
    experiment.ImagesPerTrigger(30);
    REQUIRE_NOTHROW(wrapper.Start(experiment));
    trigger_time = TimeOf([&] { wrapper.Trigger(); });
    CHECK(trigger_time >= 300ms);
    CHECK(trigger_time < 500ms);
    REQUIRE_NOTHROW(wrapper.Stop());
}

// Stop at every moment of a Start, which takes the detector 60 ms: 40 ms for two settings, 20 ms to arm
TEST_CASE("DectrisDetectorWrapper_StopDuringStart", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    detector.takes = {{"nimages", 10ms}, {"photon_energy", 10ms}, {"arm", 20ms}};
    DectrisDetectorWrapper wrapper(detector.port);
    auto experiment = DectrisExperiment(DetectorTiming::Trigger, 1000); // 10 s
    REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
    REQUIRE_NOTHROW(wrapper.Configure(experiment));

    int started = 0, stopped = 0;
    for (int round = 0; round < 60; round++) {
        // Each round has something to write
        experiment.ImagesPerTrigger(1000 + round).IncidentEnergy_keV(8.0f + 0.01f * static_cast<float>(round));
        bool start_failed = false;
        const int config_reads = detector.ConfigReads();
        std::thread start([&] {
            try {
                wrapper.Start(experiment);
            } catch (const JFJochException &e) {
                start_failed = true;
            }
        });
        // The Stop has to come after the Start: as soon as Start is seen to ask the detector something
        while (detector.ConfigReads() == config_reads)
            std::this_thread::sleep_for(100us);
        std::this_thread::sleep_for(std::chrono::milliseconds(2 * round));
        REQUIRE_NOTHROW(wrapper.Stop());
        start.join();
        REQUIRE_FALSE(detector.Armed());
        REQUIRE(WaitForState(wrapper, DetectorState::IDLE, 300ms));
        (start_failed ? stopped : started)++;
    }
    // Both happened: Stop before the end of Start, which then fails, and after it
    CHECK(stopped > 10);
    CHECK(started > 3);
}

TEST_CASE("DectrisDetectorWrapper_DetectorDoesNotAnswer", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    // The deadlines of the slow requests are minutes: shortened to 1.5 s for the test
    SimplonDeadlines deadlines;
    deadlines.config_read = deadlines.config_write = deadlines.arm = deadlines.initialize = 1500ms;
    DectrisDetectorWrapper wrapper(detector.port, deadlines);
    auto experiment = DectrisExperiment(DetectorTiming::Auto, 1500);
    REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
    REQUIRE_NOTHROW(wrapper.Configure(experiment));

    SECTION("One read of the state without an answer is not a detector that is gone") {
        detector.Set([&] { detector.takes["state"] = 1500ms; });
        std::this_thread::sleep_for(1200ms); // the snapshot thread reads once a second
        detector.Set([&] { detector.takes.clear(); });
        const auto start = std::chrono::steady_clock::now();
        while (Since(start) < 3s) {
            REQUIRE(wrapper.GetState() == DetectorState::IDLE);
            std::this_thread::sleep_for(20ms);
        }
    }
    SECTION("No answer at all") {
        const auto start = std::chrono::steady_clock::now();
        detector.Set([&] { detector.answers = false; });

        // Fast calls: each within its deadline
        CHECK(TimeOf([&] { CHECK(wrapper.GetState() == DetectorState::IDLE); }) < 20ms);
        CHECK(TimeOf([&] { wrapper.GetErrorDescription(); }) < 1200ms);
        CHECK(wrapper.GetState() == DetectorState::IDLE);
        CHECK(TimeOf([&] { CHECK_THROWS(wrapper.Stop()); }) < 5200ms);

        // After 3 s the state says so, and a slow call fails with the first read of the state
        CHECK(WaitForState(wrapper, DetectorState::NOT_CONNECTED, 3500ms - Since(start)));
        CHECK(TimeOf([&] { wrapper.GetStatus(); }) < 20ms);
        CHECK(TimeOf([&] {
            CHECK_THROWS_WITH(wrapper.Start(experiment), Catch::Matchers::ContainsSubstring("not connected"));
        }) < 2500ms);

        // The detector answers again, and a series is started at once. The stop that was not
        // answered was not for this series: it stays armed.
        detector.Set([&] { detector.answers = true; });
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        std::this_thread::sleep_for(1500ms); // the status thread has read the state more than once
        CHECK(detector.Armed());
        CHECK(wrapper.GetState() == DetectorState::WAITING);
        REQUIRE_NOTHROW(wrapper.Stop());
    }
    SECTION("A stop without an answer, and the detector comes back restarted: nothing to stop") {
        detector.Set([&] { detector.answers = false; });
        CHECK_THROWS(wrapper.Stop());
        detector.Set([&] { detector.answers = true; detector.state = "na"; });
        CHECK(WaitForState(wrapper, DetectorState::ERROR, 2500ms)); // seen without anything being called
        std::this_thread::sleep_for(1500ms);
        CHECK(detector.Commands().empty());
    }
    SECTION("No answer while a trigger waits for its images") {
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        std::chrono::milliseconds trigger_time{};
        std::string trigger_error;
        std::thread trigger([&] { trigger_time = TimeOf([&] { trigger_error = ErrorOf([&] { wrapper.Trigger(); }); }); });
        CHECK(WaitForState(wrapper, DetectorState::BUSY, 500ms));
        detector.Set([&] { detector.answers = false; });

        SECTION("Stop gives up the trigger with the disarm, and is repeated when the detector answers again") {
            CHECK(TimeOf([&] { CHECK_THROWS(wrapper.Stop()); trigger.join(); }) < 5200ms);
            CHECK(trigger_error != "");
            detector.Set([&] { detector.answers = true; });
            CHECK(detector.Armed());
            CHECK(WaitForState(wrapper, DetectorState::IDLE, 2500ms));
            CHECK_FALSE(detector.Armed());
        }
        SECTION("Without Stop the trigger is given up when the detector counts as not connected") {
            trigger.join();
            CHECK(trigger_error != "");
            CHECK(trigger_time < 4500ms);
            CHECK(wrapper.GetState() == DetectorState::NOT_CONNECTED);
        }
    }
    SECTION("No answer to a request of a slow call") {
        for (const char *request: {"threshold_energy", "nimages", "arm"}) {
            detector.Set([&] { detector.takes = {{request, 4000ms}}; });
            experiment.ImportDetectorSettings(experiment.GetDetectorSettings().EigerThreshold_keV(
                experiment.GetEigerThreshold_keV() + 1.0f));
            experiment.ImagesPerTrigger(experiment.GetFrameNumPerTrigger() + 1);
            // The state: busy with a slow call, not a detector that is gone
            std::set<DetectorState> states;
            std::chrono::milliseconds start_time{};
            std::string start_error;
            std::thread start([&] { start_time = TimeOf([&] { start_error = ErrorOf([&] { wrapper.Start(experiment); }); }); });
            for (int i = 0; i < 100; i++) {
                states.insert(wrapper.GetState());
                std::this_thread::sleep_for(10ms);
            }
            start.join();
            CHECK(start_error != "");
            CHECK(start_time >= 1500ms);
            CHECK(start_time < 2000ms);
            CHECK_FALSE(states.contains(DetectorState::NOT_CONNECTED));
            // What the detector was still doing is over before the next round; it may have armed
            std::this_thread::sleep_for(2600ms);
            REQUIRE_NOTHROW(wrapper.Stop());
        }
    }
}

TEST_CASE("DectrisDetectorWrapper_Initialize", "[detector]") {
    FakeDetector detector(SimplonDetectorConfig());
    auto experiment = DectrisExperiment(DetectorTiming::Trigger, 1000);

    SECTION("A detector left armed, in the middle of a series, is disarmed") {
        {
            DectrisDetectorWrapper wrapper(detector.port);
            REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
            REQUIRE_NOTHROW(wrapper.Configure(experiment));
            REQUIRE_NOTHROW(wrapper.Start(experiment));
        }
        REQUIRE(detector.Armed());
        DectrisDetectorWrapper wrapper(detector.port);
        REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
        CHECK_FALSE(detector.Armed());
        CHECK(wrapper.GetState() == DetectorState::IDLE);
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        REQUIRE_NOTHROW(wrapper.Stop());
    }
    SECTION("A detector that was restarted is initialized") {
        detector.Set([&] { detector.state = "na"; });
        DectrisDetectorWrapper wrapper(detector.port);
        REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
        CHECK(detector.Commands() == std::vector<std::string>{"initialize"});
        CHECK(wrapper.GetState() == DetectorState::IDLE);
    }
    SECTION("A detector that does not tell the version of its software") {
        detector.Set([&] { detector.config.erase("software_version"); });
        DectrisDetectorWrapper wrapper(detector.port);
        REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
        CHECK(wrapper.GetStatus().detector_server_version.empty());
        CHECK(wrapper.GetState() == DetectorState::IDLE);
    }
    SECTION("A detector busy with something else is left alone") {
        detector.Set([&] { detector.state = "configure"; });
        DectrisDetectorWrapper wrapper(detector.port);
        REQUIRE_THROWS_WITH(wrapper.Initialize(experiment, {}), Catch::Matchers::ContainsSubstring("busy"));
        CHECK(detector.Commands().empty());
    }
    SECTION("The same wrapper again, after the detector was away in a series") {
        experiment.ImportDetectorSettings(experiment.GetDetectorSettings().Timing(DetectorTiming::Auto));
        DectrisDetectorWrapper wrapper(detector.port);
        REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
        REQUIRE_NOTHROW(wrapper.Configure(experiment));
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        std::string trigger_error;
        std::thread trigger([&] { trigger_error = ErrorOf([&] { wrapper.Trigger(); }); });
        CHECK(WaitForState(wrapper, DetectorState::BUSY, 500ms));
        detector.Set([&] { detector.answers = false; });
        CHECK_THROWS(wrapper.Stop());
        trigger.join();
        CHECK(trigger_error != "");
        detector.Set([&] { detector.answers = true; });
        REQUIRE_NOTHROW(wrapper.Initialize(experiment, {}));
        CHECK_FALSE(detector.Armed());
        REQUIRE_NOTHROW(wrapper.Configure(experiment));
        REQUIRE_NOTHROW(wrapper.Start(experiment));
        REQUIRE_NOTHROW(wrapper.Stop());
    }
}
