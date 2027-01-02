// SPDX-FileCopyrightText: 2025 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <algorithm>
#include <base64/Base64.h>
#include <httplib.h>

#include "DectrisSimplonClient.h"

std::string to_string(SimplonState state) {
    switch (state) {
        case SimplonState::Na:        return "Na";
        case SimplonState::Ready:     return "Ready";
        case SimplonState::Initialize: return "Initialize";
        case SimplonState::Configure: return "Configure";
        case SimplonState::Acquire:   return "Acquire";
        case SimplonState::Idle:      return "Idle";
        case SimplonState::Test:      return "Test";
        case SimplonState::Error:     return "Error";
        default:                      return "Unknown";
    }
}

DectrisSimplonClient::DectrisSimplonClient(const std::string &addr, uint16_t in_port, const SimplonDeadlines &in_deadlines)
: hostname(addr), port(in_port), deadlines(in_deadlines) {
    cmd.http = Connect();
    status.http = Connect();
    trigger.http = Connect();
}

DectrisSimplonClient::~DectrisSimplonClient() = default;

std::unique_ptr<httplib::Client> DectrisSimplonClient::Connect() const {
    auto http = std::make_unique<httplib::Client>(hostname, port);
    http->set_keep_alive(true);
    // Without TCP_NODELAY a request with a body (every configuration write) waits some 40 ms for the
    // acknowledgement of its header before the body is sent
    http->set_tcp_nodelay(true);
    http->set_connection_timeout(deadlines.connect);
    return http;
}

// The whole request, from the first byte sent to the last one received
static void SetDeadline(httplib::Client &http, std::chrono::milliseconds deadline) {
    http.set_read_timeout(deadline);
    http.set_write_timeout(deadline);
    http.set_max_timeout(deadline);
}

static std::string FailureText(const httplib::Result &res) {
    if (!res)
        return to_string(res.error());
    return "HTTP" + std::to_string(res->status) + (res->body.empty() ? "" : "; " + res->body);
}

void DectrisSimplonClient::Abort() {
    for (auto *connection: {&cmd, &status, &trigger})
        connection->http->stop();
}

void DectrisSimplonClient::AbortTrigger() {
    trigger.http->stop();
}

void DectrisSimplonClient::CheckCommand(const std::string &key, const httplib::Result &res) {
    if (!res || res->status != httplib::StatusCode::OK_200)
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Command failed " + key + "; " + FailureText(res));
}

void DectrisSimplonClient::SendCommand(Connection &connection, const std::string &key,
                                       std::chrono::milliseconds deadline) {
    std::lock_guard lg(connection.m);
    SetDeadline(*connection.http, deadline);
    CheckCommand(key, connection.http->Post(GenAddr(SimplonModule::Detector, SimplonTask::Command, key)));
}

void DectrisSimplonClient::SendStopCommand(const std::string &key) {
    auto http = Connect();
    SetDeadline(*http, deadlines.stop);
    CheckCommand(key, http->Post(GenAddr(SimplonModule::Detector, SimplonTask::Command, key)));
}

void DectrisSimplonClient::SetConfig(SimplonModule element, const std::string &key, const nlohmann::json &value) {
    std::string addr = GenAddr(element, SimplonTask::Config, key);

    nlohmann::json j;
    j["value"] = value;

    std::lock_guard lg(cmd.m);
    SetDeadline(*cmd.http, deadlines.config_write);
    auto res = cmd.http->Post(addr, j.dump(), "application/json");

    if (!res || res->status != httplib::StatusCode::OK_200)
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Configure failed " + key + "; " + FailureText(res));
}

void DectrisSimplonClient::SetConfigIfDifferent(SimplonModule element, const std::string &key, float value, float tolerance) {
    auto curr_val = GetConfig(element, key).val.get<float>();

    if (std::abs(curr_val - value) > tolerance)
        SetConfig(element, key, value);
}

void DectrisSimplonClient::SetConfigIfDifferent(SimplonModule element, const std::string &key, int64_t value) {
    auto curr_val = GetConfig(element, key).val.get<int64_t>();
    if (curr_val != value)
        SetConfig(element, key, value);
}

std::string DectrisSimplonClient::GenAddr(SimplonModule element, SimplonTask task, const std::string& key) {
    std::string addr;
    switch (element) {
        case SimplonModule::Detector:
            addr += "/detector/";
            break;
        case SimplonModule::Stream:
            addr += "/stream/";
            break;
        case SimplonModule::Filewriter:
            addr += "/filewriter/";
            break;
        case SimplonModule::Monitor:
            addr += "/monitor/";
            break;
    }
    addr += "api/";
    addr += api_version;
    switch (task) {
        case SimplonTask::Config:
            addr += "/config/";
            break;
        case SimplonTask::Command:
            addr += "/command/";
            break;
        case SimplonTask::Status:
            addr += "/status/";
            break;
    }
    addr += key;
    return addr;
}

// What the detector answered to the read of a key: its value, and the limits and the unit if it has them
static SimplonConfig ParseValue(const std::string &key, const httplib::Result &res) {
    if (!res) {
        throw JFJochException(JFJochExceptionCategory::SimplonError,
                              "Get key " + key + " timeout/error: " + to_string(res.error()));
    }
    if (res->status != httplib::StatusCode::OK_200) {
        throw JFJochException(JFJochExceptionCategory::SimplonError,
                              "Get key " + key + " failed: HTTP" + std::to_string(res->status)
                              + (res->body.empty() ? "" : "; " + res->body));
    }

    try {
        auto j = nlohmann::json::parse(res->body);
        SimplonConfig ret{};
        ret.val = j["value"];
        if (j.contains("unit"))
            ret.unit = j["unit"];
        if (j.contains("min"))
            ret.min = j["min"];
        if (j.contains("max"))
            ret.max = j["max"];
        if (j.contains("allowed_values"))
            ret.allowed_values = j["allowed_values"];
        return ret;
    } catch (const std::exception &e) {
        throw JFJochException(JFJochExceptionCategory::JSON, e.what());
    }
}

SimplonConfig DectrisSimplonClient::GetConfig(SimplonModule element, const std::string &key) {
    std::lock_guard lg(cmd.m);
    SetDeadline(*cmd.http, deadlines.config_read);
    return ParseValue(key, cmd.http->Get(GenAddr(element, SimplonTask::Config, key)));
}

SimplonConfig DectrisSimplonClient::GetDetCfg(const std::string &key) {
    return GetConfig(SimplonModule::Detector, key);
}

template <class T>
T float2time(float time_in_seconds) {
    return std::chrono::duration_cast<T>(std::chrono::duration<float>(time_in_seconds));
}

void DectrisSimplonClient::ReadDetectorConfig(DetectorSetup &setup) {
    // Need to initialize to read configuration information

    if ((GetState() == SimplonState::Na)
        || (GetState() == SimplonState::Error))
        throw JFJochException(JFJochExceptionCategory::Detector,
                              "Detector state Na or Error - need to reinitialize before reading configuration");

    setup.Description(GetDetCfg( "description").val);
    setup.PixelSize_um(std::round(GetDetCfg( "x_pixel_size").val.get<float>() * 1e6f));
    setup.SerialNumber(GetDetCfg( "detector_number").val);
    setup.SensorMaterial(GetDetCfg( "sensor_material").val);
    setup.SensorThickness_um(std::round(GetDetCfg( "sensor_thickness").val.get<float>() * 1e6f));

    // Only the image depth is read: it sizes the image buffer before the first frame arrives, and
    // is replaced from the stream2 image_dtype when the detector arms. The electronic readout depth
    // is deliberately not read - nothing consumes it.
    setup.BitDepthImage(GetDetCfg("bit_depth_image").val.get<int64_t>());
    setup.MinFrameTime(float2time<std::chrono::nanoseconds>(GetDetCfg("frame_time").min.get<float>()));
    setup.MinCountTime(float2time<std::chrono::nanoseconds>(GetDetCfg("count_time").min.get<float>()));
    setup.ReadOutTime(float2time<std::chrono::nanoseconds>(GetDetCfg("detector_readout_time").val.get<float>()));

    nlohmann::json min_threshold_energy = GetDetCfg("threshold_energy").min;
    if (min_threshold_energy.is_number())
        setup.MinThreshold_keV(min_threshold_energy.get<float>() / 1000.0f);
    else
        setup.MinThreshold_keV(2.7f);

    int64_t width = GetDetCfg("x_pixels_in_detector").val.get<int64_t>();
    int64_t height = GetDetCfg( "y_pixels_in_detector").val.get<int64_t>();
    setup.Geometry(DetectorGeometryFixed(width, height));
}

void DectrisSimplonClient::InitializeDetector(DetectorSetup& setup) {
    auto state = GetState();

    if ((state == SimplonState::Na) || (state == SimplonState::Error))
        SendCommand(cmd, "initialize", deadlines.initialize);

    if (GetState() != SimplonState::Idle)
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Initialize unsuccessful");

    SetConfig(SimplonModule::Detector, "roi_mode", setup.GetDECTRISROI());
    // Configure streaming, disable file writer and monitor
    SetConfig(SimplonModule::Stream, "format", "cbor");
    SetConfig(SimplonModule::Stream, "mode", "enabled");
    SetConfig(SimplonModule::Filewriter, "mode", "disabled");
    SetConfig(SimplonModule::Monitor, "mode", "disabled");
    ReadDetectorConfig(setup);
}

void DectrisSimplonClient::TriggerAcquisition(std::chrono::milliseconds series_time) {
    // Not to wait for the trigger before: the detector refuses a second one as well
    std::unique_lock ul(trigger.m, std::try_to_lock);
    if (!ul)
        throw JFJochException(JFJochExceptionCategory::Detector,
                              "Trigger refused: the images of the last trigger are not yet taken");
    SetDeadline(*trigger.http, series_time + deadlines.trigger_margin);
    CheckCommand("trigger", trigger.http->Post(GenAddr(SimplonModule::Detector, SimplonTask::Command, "trigger")));
}

void DectrisSimplonClient::CancelAcquisition() {
    SendStopCommand("cancel");
}

void DectrisSimplonClient::EndAcquisitionFinished() {
    SendStopCommand("disarm");
}

void DectrisSimplonClient::Arm() {
    SendCommand(cmd, "arm", deadlines.arm);
}

// Empty if the detector does not tell
std::string DectrisSimplonClient::GetSoftwareVersion() {
    try {
        const auto version = GetDetCfg("software_version").val;
        return version.is_string() ? version.get<std::string>() : "";
    } catch (const JFJochException &) {
        return "";
    }
}

void DectrisSimplonClient::PrepareAcquisition(const DiffractionExperiment& experiment) {
    SetConfigIfDifferent(SimplonModule::Detector, "photon_energy", experiment.GetIncidentEnergy_keV() * 1e3f, 0.01f);
    auto thr = experiment.GetEigerThreshold_keV();
    SetConfigIfDifferent(SimplonModule::Detector, "threshold_energy", thr * 1e3f, 0.01);

    SetConfigIfDifferent(SimplonModule::Detector, "count_time", std::chrono::duration<float>(experiment.GetFrameCountTime()).count(), 1e-9);
    SetConfigIfDifferent(SimplonModule::Detector, "frame_time", std::chrono::duration<float>(experiment.GetFrameTime()).count(), 1e-9);
    SetConfigIfDifferent(SimplonModule::Detector, "nimages", experiment.GetFrameNumPerTrigger());
    SetConfigIfDifferent(SimplonModule::Detector, "ntrigger", experiment.GetNumTriggers());
}

bool DectrisSimplonClient::SetCompression(CompressionAlgorithm algorithm) {
    auto offered = GetDetCfg("compression").allowed_values;
    auto offers = [&offered](const std::string &name) {
        return std::find(offered.begin(), offered.end(), name) != offered.end();
    };

    // The detector's name of the compression: SIMPLON 1.8.0 has bitshuffle/Zstandard as experimental-bszstd
    std::string compression;
    switch (algorithm) {
        case CompressionAlgorithm::BSHUF_LZ4:
            compression = "bslz4";
            break;
        case CompressionAlgorithm::BSHUF_ZSTD:
            compression = offers("bszstd") ? "bszstd" : "experimental-bszstd";
            break;
        case CompressionAlgorithm::NO_COMPRESSION:
            compression = "none";
            break;
        default: // the detector has no other
            break;
    }

    // Every detector has bslz4
    const bool sends_it = (compression == "bslz4") || offers(compression);
    SetConfig(SimplonModule::Detector, "compression", sends_it ? compression : "bslz4");
    return sends_it;
}

void DectrisSimplonClient::ConfigureDetector(const DiffractionExperiment &experiment) {
    // Not every detector has the retrigger mode (EIGER has only normal)
    auto counting_modes = GetDetCfg("counting_mode").allowed_values;
    if ((experiment.GetDetectorMode() == DetectorMode::DarkMask)
        || (std::find(counting_modes.begin(), counting_modes.end(), "retrigger") == counting_modes.end()))
        SetConfig(SimplonModule::Detector, "counting_mode", "normal");
    else
        SetConfig(SimplonModule::Detector, "counting_mode", "retrigger");

    SetConfigIfDifferent(SimplonModule::Detector, "photon_energy", experiment.GetIncidentEnergy_keV() * 1e3f, 0.01f);
    auto thr = experiment.GetEigerThreshold_keV();
    SetConfigIfDifferent(SimplonModule::Detector, "threshold_energy", thr * 1e3f, 0.01);

    switch (experiment.GetDetectorTiming()) {
        case DetectorTiming::Auto:
            SetConfig(SimplonModule::Detector, "trigger_mode", "ints");
            break;
        case DetectorTiming::Trigger:
            SetConfig(SimplonModule::Detector, "trigger_mode", "exts");
            break;
        case DetectorTiming::Gated:
            SetConfig(SimplonModule::Detector, "trigger_mode", "extg");
            break;
        case DetectorTiming::Burst:
            throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                                  "Burst mode not supported with DECTRIS sytems");
    }

    SetConfig(SimplonModule::Detector, "trigger_start_delay", std::chrono::duration<float>(experiment.GetDetectorDelay()).count());
}

SimplonState DectrisSimplonClient::GetState() {
    nlohmann::json c;
    {
        std::lock_guard lg(status.m);
        SetDeadline(*status.http, deadlines.status);
        c = ParseValue("state", status.http->Get(GenAddr(SimplonModule::Detector, SimplonTask::Status, "state"))).val;
    }
    if (!c.is_string())
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "value must be string");

    std::string res = c.get<std::string>();

    if (res == "na")
        return SimplonState::Na;
    else if (res == "ready")
        return SimplonState::Ready;
    else if (res == "idle")
        return SimplonState::Idle;
    else if (res == "acquire")
        return SimplonState::Acquire;
    else if (res == "error")
        return SimplonState::Error;
    else if (res == "initialize")
        return SimplonState::Initialize;
    else if (res == "configure")
        return SimplonState::Configure;
    else if (res == "test")
        return SimplonState::Test;

    throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                          "State unknown " + res);
}

// List of error messages the detector reports (SIMPLON detector status "error"), as JSON text
std::string DectrisSimplonClient::GetErrorStatus() {
    auto http = Connect();
    SetDeadline(*http, deadlines.status);
    return ParseValue("error", http->Get(GenAddr(SimplonModule::Detector, SimplonTask::Status, "error"))).val.dump();
}

std::vector<uint32_t> DectrisSimplonClient::GetPixelMask() {
    auto mask = GetDetCfg("pixel_mask");
    if (!mask.val.is_object() || !mask.val.contains("shape") || !mask.val.contains("data"))
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "No pixel mask");

    const int64_t mask_height = mask.val["shape"][0].get<int64_t>();
    const int64_t mask_width = mask.val["shape"][1].get<int64_t>();

    std::vector<uint32_t> pixel_mask(mask_height * mask_width);
    macaron::Decode(mask.val["data"], pixel_mask);

    // In a ROI mode the mask is still the one of the whole detector; the ROI is its centre
    const int64_t width = GetDetCfg("x_pixels_in_detector").val.get<int64_t>();
    const int64_t height = GetDetCfg("y_pixels_in_detector").val.get<int64_t>();
    if ((width > mask_width) || (height > mask_height) || ((width == mask_width) && (height == mask_height)))
        return pixel_mask;

    std::vector<uint32_t> roi_mask(height * width);
    const int64_t x0 = (mask_width - width) / 2;
    const int64_t y0 = (mask_height - height) / 2;
    for (int64_t y = 0; y < height; y++)
        std::copy_n(pixel_mask.begin() + (y0 + y) * mask_width + x0, width, roi_mask.begin() + y * width);
    return roi_mask;
}