// SPDX-FileCopyrightText: 2025 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>

#include "../common/DetectorSetup.h"
#include "../common/DiffractionExperiment.h"

struct SimplonConfig {
    nlohmann::json min;
    nlohmann::json max;
    nlohmann::json val;
    std::vector<std::string> allowed_values;
    std::string unit;
};

enum class SimplonState {Na, Ready, Initialize, Configure, Acquire, Idle, Test, Error};

std::string to_string(SimplonState state);

// How long a request may take before it fails, whether the detector refuses the connection, does not
// answer or answers too slowly. Beside each: how long a detector that works was seen to take (SIMPLON
// 1.8.0, 1 Mpixel). The fast ones are bounds for the caller; the slow ones are meant to be longer than
// any detector needs, and only end the wait for one that is gone.
struct SimplonDeadlines {
    std::chrono::milliseconds connect{500};
    // State and error list: 0.5 ms; waits for a configuration write to end (0.25 s for the threshold)
    std::chrono::milliseconds status{1000};
    // Disarm and cancel: 2 to 8 ms, 110 ms in the middle of a series
    std::chrono::milliseconds stop{5000};
    // 1 ms for a number, 50 ms for the pixel mask
    std::chrono::milliseconds config_read{std::chrono::seconds(30)};
    // 20 ms; 0.25 s for the threshold and the photon energy
    std::chrono::milliseconds config_write{std::chrono::minutes(3)};
    // 0.1 to 0.2 s
    std::chrono::milliseconds arm{std::chrono::minutes(1)};
    // Not measured
    std::chrono::milliseconds initialize{std::chrono::minutes(10)};
    // The trigger of an internally triggered series is answered when its images are taken: their time and this
    std::chrono::milliseconds trigger_margin{std::chrono::seconds(10)};
};

namespace httplib { class Client; class Result; }

class DectrisSimplonClient {
    const std::string hostname;
    const uint16_t port;
    const SimplonDeadlines deadlines;

    // A connection is kept alive and reused. httplib::Client cannot run two requests at once, so each
    // request holds the mutex of its connection.
    struct Connection {
        std::mutex m;
        std::unique_ptr<httplib::Client> http;
    };
    // Which request goes where, so that none waits for one it has nothing to do with:
    //   cmd      configuration (read and write), initialize, arm: all that can take long
    //   status   the detector state
    //   trigger  the trigger command, answered only when an internally triggered series ends
    //   disarm, cancel and the error list each take a connection of their own: they are rare, must not
    //   wait for anything, and may come from several threads at once
    Connection cmd, status, trigger;

    enum class SimplonModule {Detector, Stream, Filewriter, Monitor};
    enum class SimplonTask {Config, Command, Status};

    constexpr static const std::string_view api_version = "1.8.0";

    static std::string GenAddr(SimplonModule element, SimplonTask task, const std::string& key);

    std::unique_ptr<httplib::Client> Connect() const;
    static void CheckCommand(const std::string &key, const httplib::Result &res);
    void SendCommand(Connection &connection, const std::string &key, std::chrono::milliseconds deadline);
    void SendStopCommand(const std::string &key);

    SimplonConfig GetDetCfg(const std::string& key);
    SimplonConfig GetConfig(SimplonModule element, const std::string &key);
    void SetConfig(SimplonModule element, const std::string &key, const nlohmann::json &value);
    void SetConfigIfDifferent(SimplonModule element, const std::string &key, float value, float tolerance);
    void SetConfigIfDifferent(SimplonModule element, const std::string &key, int64_t value);
public:
    explicit DectrisSimplonClient(const std::string& hostname, uint16_t port = 80, const SimplonDeadlines &deadlines = {});
    ~DectrisSimplonClient();

    // On the command connection. Not to be called by two threads at once: what one writes the other
    // would overwrite (DectrisDetectorWrapper runs them one at a time).
    void ReadDetectorConfig(DetectorSetup &setup);
    void ConfigureDetector(const DiffractionExperiment& experiment);
    void PrepareAcquisition(const DiffractionExperiment& experiment); // the settings of one collection
    // The compression of the images; false if the detector does not offer it and sends bslz4 instead
    bool SetCompression(CompressionAlgorithm algorithm);
    void Arm();
    void InitializeDetector(DetectorSetup& setup);
    std::string GetSoftwareVersion();
    std::vector<uint32_t> GetPixelMask();

    // Never wait for the ones above
    SimplonState GetState();
    std::string GetErrorStatus();
    void EndAcquisitionFinished(); // disarm
    void CancelAcquisition();
    // Returns when the images of the trigger are taken (internal trigger), or the detector is disarmed
    void TriggerAcquisition(std::chrono::milliseconds series_time);

    // End the requests in flight, each with an error: the trigger that waits for its images, or all
    // of them, for the time when the client is given up
    void AbortTrigger();
    void Abort();
};
