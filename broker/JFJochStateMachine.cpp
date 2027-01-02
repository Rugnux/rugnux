// SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <thread>

#include "JFJochStateMachine.h"
#include "../preview/JFJochTIFF.h"
#include "../common/CUDAWrapper.h"
#include "../common/GitInfo.h"
#include "../common/JFJochException.h"

JFJochStateMachine::JFJochStateMachine(const DiffractionExperiment& in_experiment,
                                       JFJochServices &in_services,
                                       Logger &in_logger,
                                       const SpotFindingSettings &spot_finding_settings)
        : logger(in_logger),
          services(in_services),
          experiment(in_experiment),
          pixel_mask(experiment),
          current_detector_setup(0),
          data_processing_settings(spot_finding_settings),
          pixel_mask_statistics({0, 0, 0}),
          gpu_count(get_gpu_count()) {

    SuppressTIFFErrors();
    Publish();
}

void JFJochStateMachine::Publish() {
    auto tmp = std::make_shared<Snapshot>();
    tmp->experiment = experiment;
    for (const auto &i: detector_setup) {
        DetectorListElement elem;
        elem.description = i.GetDescription();
        elem.nmodules = i.GetModulesNum();
        elem.width = i.GetGeometry().GetWidth(true);
        elem.height = i.GetGeometry().GetHeight(true);
        elem.serial_number = i.GetSerialNumber();
        elem.base_ipv4_addr = i.GetBaseIPv4Addr();
        elem.udp_interface_count = i.GetUDPInterfaceCount();
        elem.min_frame_time = i.GetMinFrameTime();
        elem.min_count_time = i.GetMinCountTime();
        elem.readout_time = i.GetReadOutTime();
        elem.detector_type = i.GetDetectorType();
        elem.pixel_size_mm = i.GetPixelSize_mm();
        tmp->detectors.detector.emplace_back(std::move(elem));
    }
    tmp->detectors.current_id = current_detector_setup;
    tmp->rugnux = services.GetRugnuxLive();

    std::unique_lock ul(snapshot_mutex);
    snapshot = std::move(tmp);
}

std::shared_ptr<const JFJochStateMachine::Snapshot> JFJochStateMachine::GetSnapshot() const {
    std::unique_lock ul(snapshot_mutex);
    return snapshot;
}

bool JFJochStateMachine::ImportPedestalG0(const JFJochReceiverOutput &receiver_output) {
    if (receiver_output.pedestal_result.empty())
        return false;

    if (receiver_output.pedestal_result.size() != experiment.GetModulesNum() * experiment.GetStorageCellNumber())
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "Mismatch in pedestal output");

    size_t gain_level = experiment.IsFixedGainG1() ? 1 : 0;

    for (int s = 0; s < experiment.GetStorageCellNumber(); s++) {
        for (int module = 0; module < experiment.GetModulesNum(); module++)
            calibration->Pedestal(module, gain_level, s)
                    = receiver_output.pedestal_result[module + s * experiment.GetModulesNum()];
    }
    SetCalibrationStatistics(calibration->GetModuleStatistics());
    return true;
}

bool JFJochStateMachine::ImportPedestalG1G2(const JFJochReceiverOutput &receiver_output, size_t gain_level,
                                            size_t storage_cell) {
    if (receiver_output.pedestal_result.empty())
        return false;

    if (receiver_output.pedestal_result.size() != experiment.GetModulesNum())
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "Mismatch in pedestal output");

    for (int i = 0; i < receiver_output.pedestal_result.size(); i++)
        calibration->Pedestal(i, gain_level, storage_cell) = receiver_output.pedestal_result[i];
    SetCalibrationStatistics(calibration->GetModuleStatistics());
    return true;
}

bool JFJochStateMachine::CalibrateJUNGFRAU() {
    if (!gain_calibration.empty()) {
        if (gain_calibration.size() != experiment.GetModulesNum())
            throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                                  "Mismatch in gain files number");
        std::unique_lock ul(m);
        for (int i = 0; i < gain_calibration.size(); i++)
            calibration->GainCalibration(i) = gain_calibration[i];
    }

    // Abandon the sequence on the first failure. Collecting G1 on top of a G0 that was never
    // measured only produces a calibration that looks complete.
    if (!TakePedestalInternalG0())
        return false;
    if (!experiment.IsFixedGainG1()) {
        for (int i = 0; i < experiment.GetStorageCellNumber(); i++) {
            if (!TakePedestalInternalG1(i))
                return false;
            if (!TakePedestalInternalG2(i))
                return false;
        }
    }
    std::unique_lock ul(m);
    pixel_mask.LoadDetectorBadPixelMask(experiment, calibration.get());
    return true;
}

void JFJochStateMachine::CalibrateDetector() {
    logger.Info("Calibration sequence started");
    bool calibrated;
    try {
        {
            std::unique_lock ul(m);
            // Status and messages must not show the previous run's prefix; calibration writes no files anyway
            experiment.FilePrefix("");
            Publish();

            pixel_mask = PixelMask(experiment);
            UpdatePixelMaskStatistics(pixel_mask.GetStatistics());

            // Only PSI JUNGFRAU has a calibration
            if (experiment.GetDetectorType() == DetectorType::JUNGFRAU)
                calibration = std::make_unique<JFCalibration>(experiment);
            else
                calibration.reset();
        }

        if (experiment.GetDetectorType() == DetectorType::EIGER) {
            // PSI EIGER - nothing to take
            calibrated = true;
        } else if (experiment.GetDetectorType() == DetectorType::DECTRIS) {
            // DECTRIS - take dark data for mask
            calibrated = TakeDarkMaskInternal();
        } else {
            // PSI JUNGFRAU - take pedestal
            calibrated = CalibrateJUNGFRAU();
        }
        // configure detector for standard operation - only worth doing if there is a calibration to
        // operate with, and a cancelled sequence has left the detector mid-abort anyway.
        // A step that returned false has set the state that ends the operation: nothing is touched
        // after it.
        if (calibrated) {
            UpdatePixelMaskStatistics(pixel_mask.GetStatistics());
            services.ConfigureDetector(experiment);
        }
    } catch (const std::exception &e) {
        logger.Error("Calibration sequence error {}", e.what());
        // The calibration is in an undefined state, so the detector has to be initialized again.
        // Error rather than Inactive: /wait_till_done and /wait_until_running answer Error with a 500
        // carrying this message, while Inactive is a bodiless 502 that loses the reason - and Inactive
        // is also what a deliberate Deactivate() leaves behind, so a failure would be indistinguishable
        // from a detector someone powered down. Initialize() clears Error, so recovery is unchanged.
        std::unique_lock ul(m);
        SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
        throw;
    }
    // The steps above report a cancellation or a failure through SetState and return false; that
    // must not be overwritten with success here.
    if (calibrated) {
        std::unique_lock ul(m);
        SetState(JFJochState::Idle, "Calibration sequence done", BrokerStatus::MessageSeverity::Success);
        logger.Info("Calibration sequence done");
    }
}

bool JFJochStateMachine::TakeDarkMaskInternal() {
    if (cancel_sequence) {
        std::unique_lock ul(m);
        SetState(JFJochState::Inactive,
                 "Mask sequence cancelled",
                 BrokerStatus::MessageSeverity::Error);
        return false;
    }

    // The detector is asked without m, so it fills a copy
    PixelMask detector_mask(pixel_mask);
    services.LoadDetectorPixelMask(detector_mask);
    {
        std::unique_lock ul(m);
        pixel_mask = detector_mask;
        UpdatePixelMaskStatistics(pixel_mask.GetStatistics());
    }

    if (experiment.GetDarkMaskNumberOfFrames() == 0)
        return true;

    DiffractionExperiment local_experiment(experiment);
    local_experiment.Mode(DetectorMode::DarkMask);

    {
        std::unique_lock ul(m);
        SetState(JFJochState::Calibration, "Dark sequence for mask calculation", BrokerStatus::MessageSeverity::Info);
    }
    services.ConfigureDetector(local_experiment);
    services.Start(local_experiment, pixel_mask, nullptr);

    auto mask_output = TriggerAndWaitForAcquisition();

    std::unique_lock ul(m);
    // A cancelled collection still hands back a full-size mask - it is built from whatever dark
    // frames arrived, and every pixel that saw none reads as good - so the size check below accepts
    // it and the sequence goes on to report a calibration it never took as done. The dark mask is a
    // single step, so unlike a pedestal sequence there is no later step whose cancel_sequence check
    // would catch it. Refuse it the way the check at the top of this function does.
    if (cancel_sequence || mask_output.receiver_output.status.cancelled) {
        SetState(JFJochState::Inactive,
                 "Mask sequence cancelled",
                 BrokerStatus::MessageSeverity::Error);
        return false;
    }

    if (mask_output.receiver_output.dark_mask_result.size() != local_experiment.GetPixelsNum()) {
        SetState(JFJochState::Error, "Mask not collected properly", BrokerStatus::MessageSeverity::Error);
        return false;
    }
    pixel_mask.LoadDarkBadPixelMask(local_experiment, mask_output.receiver_output.dark_mask_result);
    return true;
}

bool JFJochStateMachine::TakePedestalInternalG0() {
    DiffractionExperiment local_experiment(experiment);
    std::string message;
    if (local_experiment.IsFixedGainG1()) {
        local_experiment.Mode(DetectorMode::PedestalG1);
        message = "Pedestal G1";
    } else {
        local_experiment.Mode(DetectorMode::PedestalG0);
        message = "Pedestal G0";
    }

    if (local_experiment.GetStorageCellNumber() == 1)
        local_experiment.StorageCellStart(15);
    else
        local_experiment.StorageCellStart(0);

    {
        std::unique_lock ul(m);
        if (cancel_sequence) {
            SetState(JFJochState::Inactive,
                     "Pedestal sequence cancelled",
                     BrokerStatus::MessageSeverity::Error);
            return false;
        }

        if (local_experiment.GetPedestalG0Frames() == 0)
            return true;

        SetState(JFJochState::Calibration, message, BrokerStatus::MessageSeverity::Info);
    }
    services.ConfigureDetector(local_experiment);
    services.Start(local_experiment, pixel_mask, calibration.get());

    auto pedestal_output = TriggerAndWaitForAcquisition();

    std::unique_lock ul(m);
    if (!ImportPedestalG0(pedestal_output.receiver_output)) {
        SetState(JFJochState::Error,
                 "Pedestal not collected properly",
                 BrokerStatus::MessageSeverity::Error);
        return false;
    }
    return true;
}

bool JFJochStateMachine::TakePedestalInternalG1(int32_t storage_cell) {
    DiffractionExperiment local_experiment(experiment);
    local_experiment.Mode(DetectorMode::PedestalG1);

    if (local_experiment.GetStorageCellNumber() == 2)
        local_experiment.StorageCellStart((storage_cell + 15) % 16); // one previous
    else
        local_experiment.StorageCellStart(15);

    {
        std::unique_lock ul(m);
        if (cancel_sequence) {
            SetState(JFJochState::Inactive,
                     "Pedestal sequence cancelled",
                     BrokerStatus::MessageSeverity::Error);
            return false;
        }

        if (local_experiment.GetPedestalG1Frames() == 0)
            return true;

        SetState(JFJochState::Calibration,
                 "Pedestal G1   SC" + std::to_string(storage_cell),
                 BrokerStatus::MessageSeverity::Info);
    }
    services.ConfigureDetector(local_experiment);
    services.Start(local_experiment, pixel_mask, calibration.get());

    auto pedestal_output = TriggerAndWaitForAcquisition();

    std::unique_lock ul(m);
    if (!ImportPedestalG1G2(pedestal_output.receiver_output, 1, storage_cell)) {
        SetState(JFJochState::Error,
                 "Pedestal not collected properly",
                 BrokerStatus::MessageSeverity::Error);
        return false;
    }
    return true;
}

bool JFJochStateMachine::TakePedestalInternalG2(int32_t storage_cell) {
    DiffractionExperiment local_experiment(experiment);
    local_experiment.Mode(DetectorMode::PedestalG2);

    if (local_experiment.GetStorageCellNumber() == 2)
        local_experiment.StorageCellStart((storage_cell + 15) % 16); // one previous
    else
        local_experiment.StorageCellStart(15);

    {
        std::unique_lock ul(m);
        if (cancel_sequence) {
            SetState(JFJochState::Inactive,
                     "Pedestal sequence cancelled",
                     BrokerStatus::MessageSeverity::Error);
            return false;
        }

        if (local_experiment.GetPedestalG2Frames() == 0)
            return true;

        SetState(JFJochState::Calibration,
                 "Pedestal G2   SC" + std::to_string(storage_cell),
                 BrokerStatus::MessageSeverity::Info);
    }
    services.ConfigureDetector(local_experiment);
    services.Start(local_experiment, pixel_mask, calibration.get());

    auto pedestal_output = TriggerAndWaitForAcquisition();

    std::unique_lock ul(m);
    if (!ImportPedestalG1G2(pedestal_output.receiver_output, 2, storage_cell)) {
        SetState(JFJochState::Error,
                 "Pedestal not collected properly",
                 BrokerStatus::MessageSeverity::Error);
        return false;
    }
    return true;
}

void JFJochStateMachine::Initialize() {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot initialize during measurement");

    if (detector_setup.empty())
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "Detector information not provided");

    ResetError(); // Clear error, we don't care what was it
    start_exception = nullptr; // Re-initialising discards a pending start failure

    // A fresh start: no images, plots or live rugnux status from before, and no live rugnux analysis
    // or model left over from the previous user. The previous dataset's tokens go too, and with them
    // everything they protected: its settings (name, cell, ...) and the record of its collection.
    // The tokens go last, when the getters no longer have anything of that dataset to return.
    services.ClearResults();
    experiment.ImportDatasetSettings(DatasetSettings());
    {
        RugnuxLiveSettings s = services.GetRugnuxLive();
        s.enable = false;
        s.refine_solvent = false;
        s.force_still = false;
        s.stills_downsample = 1;
        s.stills_prepass_images = STILLS_PREPASS_IMAGES;
        s.model = nullptr;
        s.model_size_bytes = 0;
        services.SetRugnuxLive(s);
    }
    Publish();
    tokens.Replace({});

    logger.Info("Initialize");
    SetState(JFJochState::Busy, "Configuring indexing threads", BrokerStatus::MessageSeverity::Info);
    try {
        services.SetupIndexing(experiment.GetIndexingSettings());
    } catch (const JFJochException &e) {
        SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
        throw;
    }
    SetState(JFJochState::Busy, "Configuring detector", BrokerStatus::MessageSeverity::Info);

    scan_result = {}; // Clear scan result

    measurement = std::async(std::launch::async, &JFJochStateMachine::InitializeThread, this);
}

void JFJochStateMachine::Pedestal() {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("Must be idle to take pedestal");

    start_exception = nullptr; // A new operation supersedes a pending start failure
    cancel_sequence = false;
    SetState(JFJochState::Busy, "Updating calibration", BrokerStatus::MessageSeverity::Info);

    measurement = std::async(std::launch::async, &JFJochStateMachine::CalibrateDetector, this);
}

void JFJochStateMachine::InitializeThread() {
    try {
        // On might modify the experiment (reads DECTRIS configuration) and can take a lot of time,
        // so it works on a copy
        DiffractionExperiment local_experiment(experiment);
        services.On(local_experiment);

        std::unique_lock ul(m);
        experiment = local_experiment;
        detector_setup[current_detector_setup] = experiment.GetDetectorSetup();
        Publish();
    } catch (const std::exception &e) {
        logger.Error("Initialize error {}", e.what());
        std::unique_lock ul(m);
        SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
        throw;
    }
    cancel_sequence = false; // a cancel while the detector was switched on is not one of the calibration
    CalibrateDetector();
}

void JFJochStateMachine::Trigger() {
    services.Trigger();
}

void JFJochStateMachine::Start(const DatasetSettings &settings, bool async, std::vector<std::string> in_tokens) {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("Must be idle to start measurement");

    if (measurement.valid())
        measurement.get(); // In case measurement was running - clear thread

    // Clear before ImportDatasetSettings, which can throw: a rejected /start must not leave the
    // previous run's failure behind for the next wait call to report.
    start_exception = nullptr;

    // The same for the previous run's scan result. It is only ever replaced at the END of a
    // successful measurement, so a run that fails to start - or is rejected here - would otherwise
    // leave /scan_result answering with the last run's images, under this run's number and with
    // nothing to say they are not its own. Initialize() already clears it for the same reason.
    scan_result = {};

    // The settings are checked on a copy first, so a rejected start changes nothing below: the
    // previous run stays readable to its own token holders, and nothing of the new one is seen.
    {
        DiffractionExperiment check = experiment;
        check.ImportDatasetSettings(settings);
    }

    // The order matters. First nothing of the previous run is left readable, then the tokens
    // become the new run's, then the new run's name and cell go into the experiment: at no moment
    // are the previous run's results served under the new tokens, nor the new run's identity
    // under the previous ones. (The receiver resets these structures again when it starts.)
    // The getters read the published copy, hence the two Publish(): one on each side of the tokens.
    services.ClearResults();
    experiment.ImportDatasetSettings(DatasetSettings());
    Publish();
    tokens.Replace(std::move(in_tokens));
    experiment.ImportDatasetSettings(settings);

    cancel_sequence = false;
    if (experiment.GetStorageCellNumber() == 1)
        experiment.StorageCellStart(15);
    else
        experiment.StorageCellStart(0);

    experiment.IncrementRunNumber();
    Publish();
    data_collection_started = true;

    SetState(JFJochState::Busy, "Preparing measurement", BrokerStatus::MessageSeverity::Info);
    measurement = std::async(std::launch::async, &JFJochStateMachine::MeasurementThread, this);
    if (!async) {
        c.wait(ul, [&]() { return state != JFJochState::Busy; });
        // A synchronous start propagates the failure to the caller. The state has already been set
        // by MeasurementThread (Idle for an ordinary failure, Error for a critical detector fault).
        // start_exception is left in place - the next Start() or Initialize() clears it - so that a
        // wait call made afterwards reports the same failure instead of an apparent timeout.
        RethrowStartException();
        // A start that is answered without an error says that the detector takes a trigger. Not so
        // after a cancel: the detector is stopped, or about to be, and the collection ends as any
        // cancelled one. Best effort, as the API says: a cancel that comes just after this check
        // finds a start already answered as a good one.
        if (cancel_sequence)
            throw WrongDAQStateException("Start cancelled");
    }
}

bool JFJochStateMachine::AcceptToken(const std::optional<std::string> &authorization) const {
    return tokens.Accept(authorization);
}

BrokerStatus JFJochStateMachine::WaitTillNotBusy(std::chrono::milliseconds timeout) {
    std::unique_lock ul(m);
    c.wait_for(ul, timeout, [&]() { return state != JFJochState::Busy; });
    // An asynchronous start reports its failure here, since /start itself returned before the
    // measurement thread ran. Without this the state is plain Idle and the caller cannot tell a
    // failed start from a timeout. rethrow_exception does not consume the exception_ptr, so
    // repeated calls all report the same failure.
    RethrowStartException();
    return GetStatus();
}

void JFJochStateMachine::UpdatePixelMaskStatistics(const PixelMaskStatistics &input) {
    std::unique_lock ul(pixel_mask_statistics_mutex);
    pixel_mask_statistics = input;
}

PixelMaskStatistics JFJochStateMachine::GetPixelMaskStatistics() const {
    std::unique_lock ul(pixel_mask_statistics_mutex);
    return pixel_mask_statistics;
}

void JFJochStateMachine::MeasurementThread() {
    try {
        // Before anything is started: ask the writer whether it could write this run. A run that
        // would be refused for a file already there, or a directory that cannot be made, is
        // refused now - with no receiver built and, above all, no detector armed, so there is
        // nothing to tear down and no series left waiting for a trigger that will not come.
        services.Preflight(experiment);
        services.SetSpotFindingSettings(GetSpotFindingSettings());
        services.Start(experiment, pixel_mask, calibration.get());
        {
            std::unique_lock ul(m);
            SetState(JFJochState::Measuring, "Measuring ...", BrokerStatus::MessageSeverity::Info);
        }
    } catch (const JFJochCriticalException &e) {
        // Detector left in an undefined state - force re-initialisation via the Error state.
        logger.Error("Critical error starting measurement: {}", e.what());
        {
            std::unique_lock ul(m);
            SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
            start_exception = std::current_exception();
            start_exception_cancelled = false;
        }
        return;
    } catch (const std::exception &e) {
        // Ordinary acquisition failure - the detector is still configured/calibrated, so return to
        // Idle and let the user retry without re-initialising. services.Start has already stopped the
        // receiver it launched.
        logger.Error("Error starting measurement: {}", e.what());
        {
            std::unique_lock ul(m);
            SetState(JFJochState::Idle, e.what(), BrokerStatus::MessageSeverity::Error);
            start_exception = std::current_exception();
            start_exception_cancelled = false;
        }
        return;
    }

    try {
        auto tmp_output = WaitForAcquisition();
        {
            std::unique_lock ul(m);
            scan_result = tmp_output.receiver_output.scan_result;

            auto image_mean_time = tmp_output.receiver_output.processing_time;
            logger.Debug("Per-image mean processing time (microseconds): compression {:.0f} preprocess {:.0f} azint {:.0f} spot finding {:.0f} indexing {:.0f} refinement {:.0f} indexing analysis {:.0f} prediction {:.0f} integration {:.0f} total {:.0f}",
                        image_mean_time.compression * 1e6,
                        image_mean_time.preprocessing * 1e6,
                        image_mean_time.azint * 1e6,
                        image_mean_time.spot_finding * 1e6,
                        image_mean_time.indexing * 1e6,
                        image_mean_time.refinement * 1e6,
                        image_mean_time.indexing_analysis * 1e6,
                        image_mean_time.bragg_prediction * 1e6,
                        image_mean_time.integration * 1e6,
                        image_mean_time.processing * 1e6);

            // Priority order matters. A cancel is checked first (it legitimately leaves efficiency < 1),
            // then the hard errors (missing packets, truncated writer output). The queue-full warning is
            // only the primary status when the run otherwise succeeded - it must not mask a real error
            // by downgrading an incomplete/truncated dataset to a "reduce frame rate" warning.
            // Where it is known how many images were taken (the detector says so, or a cancelled stream
            // ends with its last image), the efficiency is of those: a cancelled collection with less
            // than all of them did lose images or packets.
            const auto &status = tmp_output.receiver_output.status;
            const auto images_taken = status.images_taken;
            if (status.cancelled && images_taken && (tmp_output.receiver_output.efficiency != 1.0)
                && (status.images_collected < images_taken.value()))
                SetState(JFJochState::Idle,
                         fmt::format("Data collection cancelled; {} of the {} images taken are missing",
                                     images_taken.value() - status.images_collected, images_taken.value()),
                         BrokerStatus::MessageSeverity::Warning);
            else if (status.cancelled && images_taken && (tmp_output.receiver_output.efficiency != 1.0))
                SetState(JFJochState::Idle,
                         fmt::format("Data collection cancelled; missing packets in the {} images taken",
                                     images_taken.value()),
                         BrokerStatus::MessageSeverity::Warning);
            else if (tmp_output.receiver_output.status.cancelled)
                SetState(JFJochState::Idle,
                         "Data collection cancelled",
                         BrokerStatus::MessageSeverity::Info);
            else if (tmp_output.receiver_output.efficiency != 1.0)
                SetState(JFJochState::Idle,
                         "Missing packets in data collection; reduce frame rate",
                         BrokerStatus::MessageSeverity::Error);
            else if (images_taken && (static_cast<int64_t>(images_taken.value()) < experiment.GetImageNum()))
                SetState(JFJochState::Idle,
                         fmt::format("Data collection ended by the detector after {} of {} images",
                                     images_taken.value(), experiment.GetImageNum()),
                         BrokerStatus::MessageSeverity::Warning);
            else if (!tmp_output.receiver_output.writer_err.empty())
                SetState(JFJochState::Idle,
                         "Writer error, written data may be incomplete: " + tmp_output.receiver_output.writer_err,
                         BrokerStatus::MessageSeverity::Error);
            else if (tmp_output.receiver_output.writer_queue_full_warning)
                SetState(JFJochState::Idle,
                         "Stream receiver (writer or downstream analysis) cannot cope with data; reduce frame rate",
                         BrokerStatus::MessageSeverity::Warning);
            else if (!tmp_output.receiver_output.analysis_warning.empty())
                SetState(JFJochState::Idle,
                         "Data collection without problems, but " + tmp_output.receiver_output.analysis_warning,
                         BrokerStatus::MessageSeverity::Warning);
            else
                SetState(JFJochState::Idle,
                         "Data collection without problems",
                         BrokerStatus::MessageSeverity::Success);
        }
    } catch (const JFJochCriticalException &e) {
        // Detector faulted during the run - it needs re-initialisation, so go to the Error state.
        logger.Error("Critical error finishing measurement: {}", e.what());
        std::unique_lock ul(m);
        SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
    } catch (const std::exception &e) {
        // Receiver/writer problem - the data may be incomplete, but the detector is still usable, so
        // return to Idle rather than forcing re-initialisation.
        logger.Error("Error finishing measurement: {}", e.what());
        std::unique_lock ul(m);
        SetState(JFJochState::Idle, e.what(), BrokerStatus::MessageSeverity::Error);
    }
}

void JFJochStateMachine::Cancel() {
    // Does not take m, which a detector operation can hold for as long as the detector needs: the
    // cancel has to be accepted whenever the broker answers at all.

    // Cancelling supersedes a pending start failure: the caller has taken the run in hand, and the
    // next wait must report what the cancel did, not what the start before it failed to do.
    start_exception_cancelled = true;

    std::unique_lock ul(cancel_mutex);
    cancel_sequence = true;
    if (acquiring)
        services.Cancel();
}

JFJochServicesOutput JFJochStateMachine::WaitForAcquisition() {
    {
        std::unique_lock ul(cancel_mutex);
        acquiring = true;
        // Cancelled while the acquisition was being set up
        if (cancel_sequence)
            services.Cancel();
    }

    JFJochServicesOutput ret;
    std::exception_ptr error;
    try {
        ret = services.Stop();
    } catch (...) {
        error = std::current_exception();
    }
    {
        std::unique_lock ul(cancel_mutex);
        acquiring = false;
    }
    if (error)
        std::rethrow_exception(error);
    return ret;
}

JFJochServicesOutput JFJochStateMachine::TriggerAndWaitForAcquisition() {
    std::exception_ptr trigger_error;
    try {
        services.Trigger();
    } catch (const std::exception &e) {
        // The receiver is running and no frame will come: the collection is ended before the
        // failure is reported
        logger.Error("Trigger failed: {}", e.what());
        trigger_error = std::current_exception();
        services.Cancel();
    }
    auto ret = WaitForAcquisition();
    if (trigger_error)
        std::rethrow_exception(trigger_error);
    return ret;
}

void JFJochStateMachine::RethrowStartException() const {
    if (start_exception && !start_exception_cancelled)
        std::rethrow_exception(start_exception);
}

void JFJochStateMachine::DebugOnly_SetState(JFJochState in_state,
                                            const std::optional<std::string> &message,
                                            BrokerStatus::MessageSeverity message_severity) {
    std::unique_lock ul(m);
    SetState(in_state, message, message_severity);
}

void JFJochStateMachine::Deactivate() {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot deactivate while the detector is busy");

    // Powering down supersedes a pending start failure. Without this it outlives the detector it
    // belongs to: every later wait call keeps rethrowing a failure from a run on hardware that is no
    // longer even on, until the next Initialize() or Start() happens to clear it.
    start_exception = nullptr;

    // The same for the last run's scan result, and for the same reason: it describes a measurement on
    // a detector that is being turned off, and Initialize() - the only way back from here - clears it
    // anyway. Leaving it would let /scan_result answer for a session that has ended.
    scan_result = {};

    // Reap the finished thread, but do not let a failure it stored stop the power-off: the state is
    // Error precisely because that run failed, and leaving the detector powered is worse than
    // losing an error message that was already reported when it happened.
    if (measurement.valid()) {
        try {
            measurement.get();
        } catch (const std::exception &e) {
            logger.Warning("Deactivating after an earlier failure: {}", e.what());
        }
    }

    // An operation carried out by this request itself: Busy keeps everything else out while the
    // detector is powered off without m
    SetState(JFJochState::Busy, "Deactivating detector", BrokerStatus::MessageSeverity::Info);
    ul.unlock();
    try {
        services.Off();
    } catch (const std::exception &e) {
        ul.lock();
        SetState(JFJochState::Error,
                 e.what(),
                 BrokerStatus::MessageSeverity::Error);
        throw;
    }
    ul.lock();
    SetState(JFJochState::Inactive,
             "Detector safe to turn off",
             BrokerStatus::MessageSeverity::Info);
}

JFJochStateMachine::~JFJochStateMachine() {
    ResetError();
}

std::optional<MeasurementStatistics> JFJochStateMachine::GetMeasurementStatistics() const {
    if (!data_collection_started)
        return {};

    MeasurementStatistics tmp{};

    const auto snap = GetSnapshot();

    tmp.file_prefix = snap->experiment.GetFilePrefix();
    tmp.run_number = snap->experiment.GetRunNumber();
    tmp.experiment_group = snap->experiment.GetExperimentGroup();

    tmp.detector_width = snap->experiment.GetXPixelsNum();
    tmp.detector_height = snap->experiment.GetYPixelsNum();
    tmp.detector_pixel_depth = snap->experiment.GetByteDepthImage();
    tmp.images_expected = snap->experiment.GetImageNum();
    tmp.unit_cell = snap->experiment.GetUnitCellString();

    auto rcv_status = services.GetReceiverStatus();
    if (rcv_status) {
        tmp.compression_ratio = rcv_status->compressed_ratio;
        tmp.images_collected = rcv_status->images_collected;
        tmp.images_sent = rcv_status->images_sent;
        tmp.images_skipped = rcv_status->images_skipped;
        tmp.cancelled = rcv_status->cancelled;
        tmp.max_image_number_sent = rcv_status->max_image_number_sent;
        tmp.max_receive_delay = rcv_status->max_receive_delay;
        tmp.indexing_rate = rcv_status->indexing_rate;
        tmp.bkg_estimate = rcv_status->bkg_estimate;
        tmp.collection_efficiency = rcv_status->efficiency;
        tmp.error_pixels = rcv_status->error_pixels;
        tmp.saturated_pixels = rcv_status->saturated_pixels;
        tmp.roi_beam_sum = rcv_status->roi_beam_sum;
        tmp.roi_beam_npixel = rcv_status->roi_beam_npixel;
        tmp.images_written = rcv_status->images_written;
    }
    return tmp;
}

std::vector<JFCalibrationModuleStatistics> JFJochStateMachine::GetCalibrationStatistics() const {
    std::unique_lock ul(calibration_statistics_mutex);
    return calibration_statistics;
}

void JFJochStateMachine::SetCalibrationStatistics(const std::vector<JFCalibrationModuleStatistics> &input) {
    std::unique_lock ul(calibration_statistics_mutex);
    calibration_statistics = input;
}

DetectorSettings JFJochStateMachine::GetDetectorSettings() const {
    return GetSnapshot()->experiment.GetDetectorSettings();
}

bool JFJochStateMachine::ImportDetectorSettings(const DetectorSettings &input) {
    // For JUNGFRAU detector, if detector settings changes key parameters
    // need to recalibrate the detector
    bool recalib = input.NeedsJUNGFRAURecalibration(experiment.GetDetectorSettings())
                   && experiment.GetDetectorType() == DetectorType::JUNGFRAU;
    experiment.ImportDetectorSettings(input);
    Publish();
    return recalib;
}

void JFJochStateMachine::LoadDetectorSettings(const DetectorSettings &settings) {
    std::unique_lock ul(m);
    switch (state) {
        case JFJochState::Inactive:
        case JFJochState::Error:
            ImportDetectorSettings(settings);
            break;
        case JFJochState::Idle:
            if (ImportDetectorSettings(settings)) {
                start_exception = nullptr; // A new operation supersedes a pending start failure
                cancel_sequence = false;
                SetState(JFJochState::Busy, "Loading settings", BrokerStatus::MessageSeverity::Info);
                measurement = std::async(std::launch::async, &JFJochStateMachine::CalibrateDetector, this);
            } else {
                // An operation carried out by this request itself: Busy keeps everything else out
                // while the detector is configured without m
                SetState(JFJochState::Busy, "Configure detector", BrokerStatus::MessageSeverity::Info);
                ul.unlock();
                try {
                    services.ConfigureDetector(experiment);
                } catch (const std::exception &e) {
                    logger.Error("Detector configuration error {}", e.what());
                    ul.lock();
                    SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
                    return;
                }
                ul.lock();
                SetState(JFJochState::Idle, "Detector configured", BrokerStatus::MessageSeverity::Info);
            }
            break;
        case JFJochState::Measuring:
        case JFJochState::Busy:
        case JFJochState::Calibration:
            throw WrongDAQStateException("Cannot change detector settings during data collection");
    }
}

DiffractionExperiment JFJochStateMachine::Experiment() {
    return GetSnapshot()->experiment;
}

BrokerStatus JFJochStateMachine::GetStatus() const {
    std::unique_lock ul(broker_status_mutex);
    BrokerStatus ret = broker_status;
    ret.progress = services.GetReceiverProgress();
    ret.gpu_count = gpu_count;
    ret.broker_version = jfjoch_version();
    return ret;
}

void JFJochStateMachine::SetState(JFJochState curr_state,
                                  const std::optional<std::string> &message,
                                  BrokerStatus::MessageSeverity message_severity) {
    {
        std::unique_lock ul(broker_status_mutex);
        state = curr_state;
        broker_status = BrokerStatus{
                .state = curr_state,
                .message = message,
                .message_severity = message_severity
        };
    }
    // m is held, so a wait function is either before its check of the state or already waiting
    c.notify_all();
}

MultiLinePlot JFJochStateMachine::GetPlots(const PlotRequest &request) const {
    return services.GetPlots(request);
}

void JFJochStateMachine::GetPlotRaw(std::vector<float> &v, PlotType type, const std::string &roi) const {
    services.GetPlotRaw(v, type, roi);
}

void JFJochStateMachine::SetSpotFindingSettings(const SpotFindingSettings &settings) {
    std::unique_lock ul(data_processing_settings_mutex);
    DiffractionExperiment::CheckDataProcessingSettings(settings);
    data_processing_settings = settings;

    services.SetSpotFindingSettings(data_processing_settings);
}

SpotFindingSettings JFJochStateMachine::GetSpotFindingSettings() const {
    std::unique_lock ul(data_processing_settings_mutex);
    return data_processing_settings;
}

void JFJochStateMachine::AddDetectorSetup(const DetectorSetup &setup) {
    // Not thread safe, only during setup

    if (detector_setup.empty()) {
        experiment.Detector(setup);
        gain_calibration = setup.GetGainCalibration();
        current_detector_setup = 0;
        pixel_mask = PixelMask(experiment);
    }
    detector_setup.emplace_back(setup);
    Publish();
}

DetectorList JFJochStateMachine::GetDetectorsList() const {
    return GetSnapshot()->detectors;
}

std::optional<DetectorStatus> JFJochStateMachine::GetDetectorStatus() const {
    return services.GetDetectorStatus();
}

void JFJochStateMachine::SelectDetector(int64_t id) {
    std::unique_lock ul(m);

    if ((id < 0) || (id >= detector_setup.size()))
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "Detector doesn't exist");

    if (IsRunning())
        throw WrongDAQStateException("Cannot change detector during data collection");

    // Do nothing if this is the same detector as currently used
    if (id == current_detector_setup)
        return;

    // Try to deactivate the current detector. Also when Inactive, which a cancelled calibration leaves
    // with the detector on: its wrapper is not to be the one the next detector is initialized with.
    SetState(JFJochState::Busy, "Deactivating existing detector");
    ul.unlock();
    try {
        services.Off();
    } catch (const std::exception &e) {
        logger.ErrorException(e);
        logger.Warning("Cannot turn off existing detector - proceeding anyway");
    }
    ul.lock(); // also when Off() failed: what follows changes the experiment

    try {
        experiment.Detector(detector_setup[id]);
        gain_calibration = detector_setup[id].GetGainCalibration();
        pixel_mask = PixelMask(experiment);
        SetState(JFJochState::Inactive, detector_setup[id].GetDescription() + " selected; please initialize");
        current_detector_setup = id;
        Publish();
    } catch (const JFJochException &e) {
        logger.ErrorException(e);
        SetState(JFJochState::Error, e.what(), BrokerStatus::MessageSeverity::Error);
        throw; // re-throw the exception, so it is populated to caller
    }
}

void JFJochStateMachine::SetRadialIntegrationSettings(const AzimuthalIntegrationSettings &settings) {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot change radial integration settings during data collection");
    experiment.ImportAzimuthalIntegrationSettings(settings);
    Publish();
}

AzimuthalIntegrationSettings JFJochStateMachine::GetRadialIntegrationSettings() const {
    return GetSnapshot()->experiment.GetAzimuthalIntegrationSettings();
}

bool JFJochStateMachine::IsRunning() const {
    switch (state) {
        case JFJochState::Inactive:
        case JFJochState::Error:
        case JFJochState::Idle:
            return false;
        case JFJochState::Measuring:
        case JFJochState::Busy:
        case JFJochState::Calibration:
            return true;
        default:
            throw JFJochException(JFJochExceptionCategory::InputParameterInvalid, "State unknown");
    }
}

BrokerStatus JFJochStateMachine::WaitTillMeasurementDone() {
    std::unique_lock ul(m);

    c.wait(ul, [&] { return !IsRunning(); });

    // A start that failed asynchronously never reached Measuring, so the state is Idle and would
    // otherwise be reported as a successfully finished collection.
    RethrowStartException();

    return GetStatus();
}

BrokerStatus JFJochStateMachine::WaitTillMeasurementDone(std::chrono::milliseconds timeout) {
    std::unique_lock ul(m);

    c.wait_for(ul, timeout, [&] { return !IsRunning(); });

    RethrowStartException();

    return GetStatus();
}

void JFJochStateMachine::ResetError() noexcept {
    try {
        if (measurement.valid())
            measurement.get();
    } catch (...) {
    }
}

std::string JFJochStateMachine::GetPreviewJPEG(const PreviewImageSettings &settings, int64_t image_number) const {
    return services.GetPreviewJPEG(settings, image_number);
}

std::string JFJochStateMachine::GetPreviewTIFF(int64_t image_number) const {
    return services.GetPreviewTIFF(image_number);
}

std::string JFJochStateMachine::GetPedestalTIFF(size_t gain_level, size_t sc) const {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("Pedestal can be only retrieved in Idle state");

    if ((experiment.GetDetectorSetup().GetDetectorType() == DetectorType::JUNGFRAU) && calibration) {
        auto tmp = calibration->GetPedestal(gain_level, sc);
        CompressedImage image(tmp, RAW_MODULE_COLS, RAW_MODULE_LINES * experiment.GetModulesNum());
        return WriteTIFFToString(image);
    } else
        return {};
}

void JFJochStateMachine::LoadInternalGeneratorImage(const void *data, size_t size, uint64_t image_number) {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("Can change internal generator image only when detector in Idle state");

    if ((size != experiment.GetPixelsNum() * sizeof(uint16_t))
        && (size != experiment.GetModulesNum() * RAW_MODULE_SIZE * sizeof(uint16_t)))
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Image size doesn't match current detector");

    if (image_number >= experiment.GetInternalPacketGeneratorImages())
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Image for internal generator out of bounds");

    std::vector<uint16_t> image(size / sizeof(uint16_t));
    memcpy(image.data(), data, size);

    services.LoadInternalGeneratorImage(experiment, image, image_number);
}

void JFJochStateMachine::LoadInternalGeneratorImageTIFF(const std::string &s, uint64_t image_number) {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("Can change internal generator image only when detector in Idle state");

    if (image_number >= experiment.GetInternalPacketGeneratorImages())
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Image for internal generator out of bounds");

    uint32_t cols, lines;
    auto v = ReadTIFFFromString16(s, cols, lines);
    if (((cols == experiment.GetXPixelsNum()) && (lines == experiment.GetYPixelsNum()))
        || ((cols == RAW_MODULE_COLS) && (lines == RAW_MODULE_LINES * experiment.GetModulesNum())))
        services.LoadInternalGeneratorImage(experiment, v, image_number);
    else
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Image size doesn't match current detector");
}

void JFJochStateMachine::SetROIDefinition(const ROIDefinition &input) {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("ROI can be modified only when detector is not running");

    input.CheckNames();
    experiment.ROI().SetROI(input);
    Publish();
}

ROIDefinition JFJochStateMachine::GetROIDefintion() const {
    return GetSnapshot()->experiment.ROI().GetROIDefinition();
}

std::vector<uint64_t> JFJochStateMachine::GetXFELPulseID() const {
    std::vector<uint64_t> ret;
    services.GetXFELPulseID(ret);
    return ret;
}

std::vector<uint64_t> JFJochStateMachine::GetXFELEventCode() const {
    std::vector<uint64_t> ret;
    services.GetXFELEventCode(ret);
    return ret;
}

std::string JFJochStateMachine::GetFullPixelMaskTIFF() const {
    std::unique_lock ul(m);
    if (state == JFJochState::Inactive)
        return {};

    std::vector v = pixel_mask.GetMask(experiment);
    CompressedImage mask_image(v, experiment.GetXPixelsNum(), experiment.GetYPixelsNum());
    return WriteTIFFToString(mask_image);
}

std::string JFJochStateMachine::GetUserPixelMaskTIFF() const {
    std::unique_lock ul(m);

    if (state == JFJochState::Inactive)
        return {};

    std::vector v = pixel_mask.GetUserMask(experiment);
    CompressedImage mask_image(v, experiment.GetXPixelsNum(), experiment.GetYPixelsNum());
    return WriteTIFFToString(mask_image);
}

std::vector<uint32_t> JFJochStateMachine::GetFullPixelMask() const {
    std::unique_lock ul(m);
    if (state == JFJochState::Inactive)
        return {};

    return pixel_mask.GetMask(experiment);
}

std::vector<uint32_t> JFJochStateMachine::GetUserPixelMask() const {
    std::unique_lock ul(m);
    if (state == JFJochState::Inactive)
        return {};

    return pixel_mask.GetUserMask(experiment);
}

void JFJochStateMachine::SetUserPixelMask(const std::vector<uint32_t> &v) {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("User mask can be only modified in Idle state");

    try {
        pixel_mask.LoadUserMask(experiment, v);
        UpdatePixelMaskStatistics(pixel_mask.GetStatistics());
    } catch (const JFJochException &e) {
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Problem handling user mask " + std::string(e.what()));
    }
}

void JFJochStateMachine::SetUserPixelMask(const CompressedImage &image) {
    std::unique_lock ul(m);

    if (state != JFJochState::Idle)
        throw WrongDAQStateException("User mask can be only modified in Idle state");

    try {
        pixel_mask.LoadUserMask(experiment, image);
        UpdatePixelMaskStatistics(pixel_mask.GetStatistics());
    } catch (const JFJochException &e) {
        throw JFJochException(JFJochExceptionCategory::InputParameterInvalid,
                              "Problem handling user mask " + std::string(e.what()));
    }
}

InstrumentMetadata JFJochStateMachine::GetInstrumentMetadata() const {
    return GetSnapshot()->experiment.GetInstrumentMetadata();
}

void JFJochStateMachine::LoadInstrumentMetadata(const InstrumentMetadata &settings) {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot change instrument metadata during data collection");
    experiment.ImportInstrumentMetadata(settings);
    Publish();
}

ImageFormatSettings JFJochStateMachine::GetImageFormatSettings() const {
    return GetSnapshot()->experiment.GetImageFormatSettings();
}

void JFJochStateMachine::LoadImageFormatSettings(const ImageFormatSettings &settings) {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot change image format settings during data collection");

    bool recalc_mask = (experiment.GetPedestalG0RMSLimit() != settings.GetPedestalG0RMSLimit());

    experiment.ImportImageFormatSettings(settings);
    Publish();

    if (recalc_mask)
        pixel_mask.LoadDetectorBadPixelMask(experiment, calibration.get());
    else
        pixel_mask.CalcEdgePixels(experiment);

    UpdatePixelMaskStatistics(pixel_mask.GetStatistics());
}

void JFJochStateMachine::RawImageFormatSettings() {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot change instrument metadata during data collection");

    experiment.Raw();
    Publish();
}

void JFJochStateMachine::ConvImageFormatSettings() {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot change instrument metadata during data collection");

    experiment.Conversion();
    Publish();
}

std::vector<DeviceStatus> JFJochStateMachine::GetDeviceStatus() const {
    return services.GetDeviceStatus();
}

void JFJochStateMachine::SetPreviewSocketSettings(const ZMQPreviewSettings &input) {
    services.SetPreviewSocketSettings(input);
}

ZMQPreviewSettings JFJochStateMachine::GetPreviewSocketSettings() {
    return services.GetPreviewSocketSettings();
}

void JFJochStateMachine::SetMetadataSocketSettings(const ZMQMetadataSettings &input) {
    services.SetMetadataSocketSettings(input);
}

ZMQMetadataSettings JFJochStateMachine::GetMetadataSocketSettings() {
    return services.GetMetadataSocketSettings();
}

void JFJochStateMachine::GetStartMessageFromBuffer(std::vector<uint8_t> &v) {
    return services.GetStartMessageFromBuffer(v);
}

void JFJochStateMachine::GetImageFromBuffer(std::vector<uint8_t> &v, int64_t image_number) {
    services.GetImageFromBuffer(v, image_number);
}

ImageBufferStatus JFJochStateMachine::GetImageBufferStatus() const {
    return services.GetImageBufferStatus();
}

void JFJochStateMachine::ClearImageBuffer() const {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot clear image buffer during data collection");

    services.ClearImageBuffer();
}

FileWriterSettings JFJochStateMachine::GetFileWriterSettings() const {
    return GetSnapshot()->experiment.GetFileWriterSettings();
}

void JFJochStateMachine::LoadFileWriterSettings(const FileWriterSettings &settings) {
    std::unique_lock ul(m);

    if (IsRunning())
        throw WrongDAQStateException("Cannot change instrument metadata during data collection");
    experiment.ImportFileWriterSettings(settings);
    Publish();
}

IndexingSettings JFJochStateMachine::GetIndexingSettings() const {
    return GetSnapshot()->experiment.GetIndexingSettings();
}

void JFJochStateMachine::SetRugnuxLive(bool enable, int64_t reserved_cpus, double deadline_s, bool refine_solvent,
                                       bool force_still, int64_t stills_downsample,
                                       int64_t stills_prepass_images) {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot change rugnux settings during data collection");
    RugnuxLiveSettings s = services.GetRugnuxLive();
    s.enable = enable;
    s.reserved_cpus = reserved_cpus;
    s.deadline_s = deadline_s;
    s.refine_solvent = refine_solvent;
    s.force_still = force_still;
    s.stills_downsample = stills_downsample;
    s.stills_prepass_images = stills_prepass_images;
    services.SetRugnuxLive(s);
    Publish();
}

void JFJochStateMachine::SetRugnuxModel(std::shared_ptr<const RugnuxModel> model, int64_t size_bytes) {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot change rugnux model during data collection");
    services.SetRugnuxModel(std::move(model), size_bytes);
    Publish();
}

RugnuxLiveSettings JFJochStateMachine::GetRugnuxLive() const {
    return GetSnapshot()->rugnux;
}

RugnuxLiveSnapshot JFJochStateMachine::GetRugnuxStatus() const {
    return services.GetRugnuxStatus();
}

void JFJochStateMachine::ClearRugnuxStatus() const {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot clear the rugnux result during data collection");
    services.ClearRugnuxStatus();
}

void JFJochStateMachine::SetIndexingSettings(const IndexingSettings &input) {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot change instrument metadata during data collection");
    experiment.ImportIndexingSettings(input);
    Publish();
    try {
        services.SetupIndexing(input);
    } catch (const JFJochException &e) {
        logger.ErrorException(e);
        SetState(JFJochState::Error,
                 e.what(),
                 BrokerStatus::MessageSeverity::Error);
        throw;
    }
}

BraggIntegrationSettings JFJochStateMachine::GetBraggIntegrationSettings() const {
    return GetSnapshot()->experiment.GetBraggIntegrationSettings();
}

void JFJochStateMachine::SetBraggIntegrationSettings(const BraggIntegrationSettings &input) {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot change Bragg integration settings during data collection");
    // The analysis engines read the integrator mode off the experiment when they are built at the start
    // of the next run, so importing it here is all that is needed.
    experiment.ImportBraggIntegrationSettings(input);
    Publish();
}

std::optional<ScanResult> JFJochStateMachine::GetScanResult() const {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot check scan result, when running");

    return scan_result;
}

DarkMaskSettings JFJochStateMachine::GetDarkMaskSettings() const {
    return GetSnapshot()->experiment.GetDarkMaskSettings();
}

void JFJochStateMachine::SetDarkMaskSettings(const DarkMaskSettings &settings) {
    std::unique_lock ul(m);
    if (IsRunning())
        throw WrongDAQStateException("Cannot change dark mask calculation settings during data collection");
    experiment.ImportDarkMaskSettings(settings);
    Publish();
    if ((experiment.GetDetectorType() == DetectorType::DECTRIS) && (state == JFJochState::Idle)) {
        // Need to redo the calibration
        start_exception = nullptr; // A new operation supersedes a pending start failure
        cancel_sequence = false;
        SetState(JFJochState::Busy, "Loading settings", BrokerStatus::MessageSeverity::Info);
        measurement = std::async(std::launch::async, &JFJochStateMachine::CalibrateDetector, this);
    }
}

ImagePusherStatus JFJochStateMachine::GetImagePusherStatus() const {
    return services.GetImagePusherStatus();
}
