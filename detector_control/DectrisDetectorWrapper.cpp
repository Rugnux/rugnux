// SPDX-FileCopyrightText: 2025 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only
#include "DectrisDetectorWrapper.h"

// The turn of a slow call: taken in the order of arrival, given back when the call ends
class DectrisDetectorWrapper::SlowCall {
    DectrisDetectorWrapper &wrapper;
public:
    explicit SlowCall(DectrisDetectorWrapper &in_wrapper) : wrapper(in_wrapper) {
        std::unique_lock ul(wrapper.slow_mutex);
        const uint64_t my_turn = wrapper.slow_calls_arrived++;
        wrapper.slow_cv.wait(ul, [&] { return wrapper.slow_calls_done == my_turn; });
    }
    ~SlowCall() {
        {
            std::unique_lock ul(wrapper.slow_mutex);
            wrapper.slow_calls_done++;
        }
        wrapper.slow_cv.notify_all();
    }
};

DectrisDetectorWrapper::DectrisDetectorWrapper(uint16_t simplon_port, const SimplonDeadlines &in_deadlines)
    : port(simplon_port), deadlines(in_deadlines),
      status_thread([this](std::stop_token stop) { StatusThread(stop); }) {}

DectrisDetectorWrapper::~DectrisDetectorWrapper() {
    // Neither the status thread nor an open trigger is waited for longer than they need to notice
    status_thread.request_stop();
    if (auto client = simplon.load())
        client->Abort();
}

// Armed or busy: a state that ends by itself
static bool IsActive(SimplonState state) {
    return (state != SimplonState::Idle) && (state != SimplonState::Na) && (state != SimplonState::Error);
}

// As in the dataset settings
static std::string CompressionName(CompressionAlgorithm algorithm) {
    switch (algorithm) {
        case CompressionAlgorithm::BSHUF_LZ4:
            return "bslz4";
        case CompressionAlgorithm::BSHUF_ZSTD:
            return "bszstd";
        case CompressionAlgorithm::BSHUF_ZSTD_RLE:
            return "bszstd_rle";
        case CompressionAlgorithm::BSHUF_ZSTD_RLE_HUFF:
            return "bszstd_rlehuf";
        default:
            return "none";
    }
}

void DectrisDetectorWrapper::StatusThread(std::stop_token stop) {
    std::mutex sleep_mutex;
    std::condition_variable_any sleep;
    bool answers = true;
    auto next_read = std::chrono::steady_clock::now();
    while (!stop.stop_requested()) {
        bool active;
        {
            std::lock_guard lg(snapshot_mutex);
            active = IsActive(state);
        }
        auto client = simplon.load();
        if (client && (active || (std::chrono::steady_clock::now() >= next_read))) {
            next_read = std::chrono::steady_clock::now() + STATUS_PERIOD;
            try {
                ReadState();
                if (!answers)
                    logger.Info("Detector answers again");
                answers = true;
                if (stop_not_answered)
                    RepeatStop();
            } catch (const JFJochException &e) {
                if (answers)
                    logger.Warning("{}", e.what());
                answers = false;
                // Nobody is left to answer a trigger that is waiting
                if (!Answers())
                    client->AbortTrigger();
            }
        }
        std::unique_lock ul(sleep_mutex);
        sleep.wait_for(ul, stop, STATUS_PERIOD_ACTIVE, [] { return false; });
    }
}

// Asks the detector for its state and puts it into the snapshot
SimplonState DectrisDetectorWrapper::ReadState() {
    std::lock_guard lg(read_mutex);
    auto client = simplon.load();
    if (!client)
        throw JFJochException(JFJochExceptionCategory::Detector, "Detector not connected");

    SimplonState new_state;
    try {
        new_state = client->GetState();
    } catch (const JFJochException &e) {
        throw JFJochException(JFJochExceptionCategory::Detector,
                              std::string("Detector not connected: ") + e.what());
    }
    std::lock_guard snapshot_lg(snapshot_mutex);
    state = new_state;
    last_answer = std::chrono::steady_clock::now();
    return new_state;
}

// The stop that the detector did not answer, now that it answers. It takes its turn as the slow
// calls do, so that it does not come between the state read and the arm of a Start: a Start that
// found the detector idle has nothing to lose to it. It is not a Stop() for the Start that waits.
void DectrisDetectorWrapper::RepeatStop() {
    SlowCall turn(*this);
    if (!stop_not_answered)
        return;
    const auto found = ReadState();
    if ((found == SimplonState::Ready) || (found == SimplonState::Acquire)) {
        logger.Info("Repeating the stop that the detector did not answer");
        simplon.load()->EndAcquisitionFinished();
    }
    stop_not_answered = false;
}

// What Configure, Start and Deactivate ask for: a detector that answers and is doing nothing
void DectrisDetectorWrapper::ReadStateIdle() {
    switch (ReadState()) {
        case SimplonState::Idle:
            stop_not_answered = false; // no series is left for it to stop
            return;
        case SimplonState::Na:
        case SimplonState::Error:
            throw JFJochCriticalException("Detector in error state");
        default:
            throw JFJochException(JFJochExceptionCategory::Detector, "Detector busy");
    }
}

bool DectrisDetectorWrapper::Answers() const {
    std::lock_guard lg(snapshot_mutex);
    return last_answer && (std::chrono::steady_clock::now() - *last_answer <= NOT_CONNECTED_AFTER);
}

DetectorState DectrisDetectorWrapper::GetState() const {
    if (!simplon.load())
        return DetectorState::NOT_CONNECTED;

    if (!Answers()) {
        std::lock_guard lg(slow_mutex);
        return (slow_calls_arrived != slow_calls_done) ? DetectorState::BUSY : DetectorState::NOT_CONNECTED;
    }

    SimplonState snapshot_state;
    {
        std::lock_guard lg(snapshot_mutex);
        snapshot_state = state;
    }

    switch (snapshot_state) {
        case SimplonState::Ready:
            return DetectorState::WAITING;
        case SimplonState::Initialize:
        case SimplonState::Configure:
        case SimplonState::Acquire:
        case SimplonState::Test:
            return DetectorState::BUSY;
        case SimplonState::Idle:
            return DetectorState::IDLE;
        default:
        case SimplonState::Error:
        case SimplonState::Na:
            return DetectorState::ERROR;
    }
}

DetectorStatus DectrisDetectorWrapper::GetStatus() const {
    DetectorStatus ret{.detector_state = GetState()};
    std::lock_guard lg(snapshot_mutex);
    ret.detector_server_version = software_version;
    return ret;
}

std::string DectrisDetectorWrapper::GetErrorDescription() const {
    auto client = simplon.load();
    if (!client)
        return {};
    std::string ret;
    {
        std::lock_guard lg(snapshot_mutex);
        if (last_answer)
            ret = "SIMPLON state " + to_string(state) + ", read "
                  + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - *last_answer).count()) + " ms ago";
        else
            ret = "SIMPLON state never read";
    }
    try {
        ret += ", errors " + client->GetErrorStatus();
    } catch (const JFJochException &e) {
        ret += std::string(", errors unreadable (") + e.what() + ")";
    }
    return ret;
}

void DectrisDetectorWrapper::Initialize(DiffractionExperiment &experiment,
                                        const std::vector<AcquisitionDeviceNetConfig> &net_config) {
    if (experiment.GetDetectorType() != DetectorType::DECTRIS)
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "DectrisDetectorWrapper needs DECTRIS detector");

    if (experiment.GetDetectorModuleHostname().size() > 1)
        throw JFJochException(JFJochExceptionCategory::Detector,
                              "DectrisDetectorWrapper needs DECTRIS detector");

    SlowCall turn(*this);

    std::shared_ptr<DectrisSimplonClient> client;
    if (!experiment.GetDetectorModuleHostname().empty())
        client = std::make_shared<DectrisSimplonClient>(experiment.GetDetectorModuleHostname()[0], port, deadlines);
    // A trigger still open on the old connection would never be answered by a detector that went away
    if (auto old_client = simplon.exchange(client))
        old_client->Abort();
    stop_not_answered = false; // a detector found armed is disarmed below
    if (!client)
        return;

    auto found = ReadState();
    if ((found == SimplonState::Ready) || (found == SimplonState::Acquire)) {
        logger.Warning("Detector found armed (state {}): disarming", to_string(found));
        client->EndAcquisitionFinished();
        found = ReadState();
    }
    if (IsActive(found))
        throw JFJochException(JFJochExceptionCategory::Detector, "Detector busy");

    client->InitializeDetector(experiment.Detector());
    auto version = client->GetSoftwareVersion();
    {
        std::lock_guard lg(snapshot_mutex);
        software_version = version;
    }
    ReadState();
}

void DectrisDetectorWrapper::Configure(const DiffractionExperiment &experiment) {
    SlowCall turn(*this);
    ReadStateIdle();
    simplon.load()->ConfigureDetector(experiment);
    ReadState();
}

void DectrisDetectorWrapper::Start(const DiffractionExperiment &experiment) {
    const uint64_t stops_before = stops;

    SlowCall turn(*this);
    ReadStateIdle();
    auto client = simplon.load();
    client->PrepareAcquisition(experiment);
    if (!client->SetCompression(experiment.GetCompressionAlgorithm()))
        logger.Warning("Detector does not offer the compression of this collection ({}): it sends bslz4",
                       CompressionName(experiment.GetCompressionAlgorithm()));
    series_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        experiment.GetFrameTime() * experiment.GetFrameNumPerTrigger());

    if (stops != stops_before)
        throw JFJochException(JFJochExceptionCategory::Detector, "Detector stopped before it was armed");
    client->Arm();
    if (stops != stops_before) {
        client->EndAcquisitionFinished();
        throw JFJochException(JFJochExceptionCategory::Detector, "Detector stopped while it was armed");
    }
    // Not to be skipped: without it the snapshot could still say idle, as if the series were over
    ReadState();
}

void DectrisDetectorWrapper::Stop() {
    stops++;
    auto client = simplon.load();
    if (!client)
        return;
    try {
        client->EndAcquisitionFinished();
        stop_not_answered = false;
    } catch (...) {
        // The status thread repeats the stop when the detector answers again. A trigger that is
        // waiting will not be answered by a detector that did not take the disarm.
        stop_not_answered = true;
        client->AbortTrigger();
        throw;
    }
}

void DectrisDetectorWrapper::Trigger() {
    if (auto client = simplon.load())
        client->TriggerAcquisition(series_time);
}

void DectrisDetectorWrapper::Deactivate() {
    SlowCall turn(*this);
    ReadStateIdle();
}

void DectrisDetectorWrapper::LoadPixelMask(PixelMask &mask) {
    SlowCall turn(*this);
    if (auto client = simplon.load())
        mask.LoadDECTRISBadPixelMask(client->GetPixelMask());
}
