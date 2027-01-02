// SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include "JFJochServices.h"

#include "../common/JFJochException.h"
#include "../image_analysis/structure_refinement/ModelGrid.h"
#include "../image_analysis/structure_refinement/ModelValidation.h"
#include "../detector_control/SLSDetectorLoader.h"
#include "../detector_control/DectrisDetectorWrapper.h"

#include <thread>

// Between a PSI detector answering the stop command and the cancel of the card. The last packets are on a direct link
// or one switch, microseconds away, and the card keeps nothing back on a cancel: frames it is collecting are written
// to the host first. So this is not for the card, but a margin over a detector that answers before its last packet.
constexpr std::chrono::milliseconds DETECTOR_STOP_SETTLE(10);

JFJochServices::JFJochServices(Logger &in_logger) : logger(in_logger) {}

void JFJochServices::Preflight(const DiffractionExperiment& experiment) {
    if (receiver == nullptr)
        return;
    receiver->Preflight(experiment);
}

void JFJochServices::Start(const DiffractionExperiment& experiment,
                           const PixelMask &pixel_mask,
                           const JFCalibration *calibration) {
    logger.Info("Measurement start for: {}", experiment.GetFilePrefix());

    cannot_stop_detector = false;
    cancel_requested = false;

    // What the atoms of a model scatter with in this collection, for the model step of Rugnux Live
    UseElectronFormFactors(experiment.IsElectronSource());

    if (receiver == nullptr) {
        logger.Debug("   Done!");
        return;
    }

    logger.Debug("   ... receiver start");
    if (image_puller)
        image_puller->ResumeAndClear();
    receiver->Start(experiment, pixel_mask, calibration, image_puller);

    // From here the receiver is running asynchronously. If starting the detector fails, the
    // receiver is stopped again, whatever the detector does, and the failure is propagated.
    std::exception_ptr start_error;
    std::string start_message;
    try {
        if (const auto det = detector.load(); det && !experiment.IsUsingInternalPacketGen()) {
            logger.Debug("   ... detector start");
            det->Start(experiment);
        }
    } catch (const std::exception &e) {
        if (cancel_requested) {
            // Cancel() got to the detector first, and its stop wins over the start: not a failure.
            // The collection goes on to Stop(), which ends it as any cancelled one.
            logger.Info("   ... detector not started ({}) - cancelled", e.what());
            return;
        }
        logger.Error("   ... detector failed to start ({}) - stopping detector and receiver", e.what());
        start_error = std::current_exception();
        start_message = e.what();
    }

    if (start_error) {
        // The detector may have armed before failing (a start command that was not answered), so it
        // is stopped too: this is also how it is known whether the detector is under control.
        const std::string stop_error = StopDetector();

        receiver->Cancel(false);
        try {
            receiver->Stop();
        } catch (const std::exception &e) {
            logger.Warning("Receiver stop after failed start reported: {}", e.what());
        }
        if (image_puller)
            image_puller->Suspend();

        // A detector that can be neither started nor stopped is not under control: only a new
        // initialization helps, so the failure is critical (state Error). One that was stopped
        // keeps the failure it reported (an ordinary one leaves the broker Idle for a retry).
        if (!stop_error.empty())
            throw JFJochCriticalException("Detector failed to start (" + start_message
                                          + ") and could not be stopped (" + stop_error + ")");
        std::rethrow_exception(start_error);
    }

    logger.Debug("   Done!");
}

void JFJochServices::Off() {
    // Disconnect explicitly rather than relying on the destructor: the receiver service keeps its
    // own shared_ptr to the puller of the last run, so dropping this one does not necessarily close
    // the socket, and a puller left connected keeps taking its share of the detector stream.
    if (image_puller)
        image_puller->Disconnect();
    image_puller.reset();

    // Dropped also if it cannot be deactivated
    if (const auto det = detector.exchange(nullptr))
        det->Deactivate();
}

void JFJochServices::On(DiffractionExperiment &x) {
    if (x.IsUsingInternalPacketGen() || (receiver == nullptr))  {
        detector.store(nullptr);
    } else {
        logger.Info("Detector on");

        // The previous puller has to be disconnected before the new one connects. Dropping the
        // shared_ptr is not enough: the receiver service keeps its own reference to the puller of
        // the last run, so the socket would stay open - and two PULL sockets on the same DECTRIS
        // stream share the messages round-robin, so the old one silently swallows half of the
        // stream, the start message included. The run then never starts and the receiver waits for
        // a start message that has already been thrown away.
        if (image_puller)
            image_puller->Disconnect();

        // One wrapper for as long as the detector is the same (Off() drops it, and another detector
        // is selected only after Off()): initializing it again is all that a detector which was away
        // needs, and there are never two wrappers talking to one detector.
        auto det = detector.load();
        if (!det) {
            if (test_detector) {
                det = test_detector();
            } else {
                switch (x.GetDetectorType()) {
                    case DetectorType::EIGER:
                    case DetectorType::JUNGFRAU:
                        det = MakeSLSDetector(x.GetDetectorSetup().GetSLSDetectorVersion());
                        break;
                    case DetectorType::DECTRIS:
                        det = std::make_shared<DectrisDetectorWrapper>();
                        break;
                }
            }
        }
        if (x.GetDetectorType() == DetectorType::DECTRIS && !test_detector) {
            image_puller = std::make_shared<ZMQImagePuller>(x.GetDetectorSetup().GetDECTRISStream2Addr());
            image_puller->Suspend();
        } else
            image_puller.reset();
        det->Initialize(x, receiver->GetNetworkConfig());
        detector.store(det); // a new one is kept only if it could be initialized
        logger.Info("   ... done");
    }
}

// Waits until the detector has ended the collection. Returns what is wrong with the detector, or an
// empty string if it is idle. Does not throw: the caller has a receiver to stop in every case.
std::string JFJochServices::WaitForDetectorIdle(const DetectorWrapper &det) {
    logger.Debug("Wait for detector idle");
    DetectorState state;
    try {
        state = det.GetState();
        while ((!cannot_stop_detector)
               && ((state == DetectorState::WAITING) || (state == DetectorState::BUSY))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            state = det.GetState();
        }
    } catch (const std::exception &e) {
        logger.Error("   ... detector does not answer: {}", e.what());
        return std::string("Detector communication error: ") + e.what();
    }

    if (state == DetectorState::IDLE) {
        logger.Debug("   ... detector idle");
        return {};
    }

    std::string description;
    try {
        description = det.GetErrorDescription();
    } catch (const std::exception &e) {
        description = e.what();
    }
    logger.Error("   ... detector not idle: state {}{}; {}", to_string(state),
                 cannot_stop_detector ? " (stop command failed)" : "", description);
    if (state == DetectorState::NOT_CONNECTED)
        return "Detector communication error: detector not connected";
    if (cannot_stop_detector)
        return "Detector could not be stopped";
    return "Error in detector operation";
}

// Returns what went wrong, or an empty string. Does not throw.
std::string JFJochServices::StopDetector() {
    try {
        if (const auto det = detector.load())
            det->Stop();
    } catch (const std::exception &e) {
        logger.Error("Cannot stop detector: {}", e.what());
        return e.what();
    }
    return {};
}

std::optional<uint64_t> JFJochServices::CollectedImages(const DetectorWrapper &det) const {
    // A detector that did not take the stop command is not asked anything more
    if (cannot_stop_detector)
        return {};
    try {
        const auto images = det.GetCollectedImages();
        if (images)
            logger.Info("Detector took {} images", images.value());
        return images;
    } catch (const std::exception &e) {
        logger.Warning("Cannot read the number of images from the detector: {}", e.what());
        return {};
    }
}

JFJochServicesOutput JFJochServices::Stop() {
    JFJochServicesOutput ret{};

    // Captured as an exception_ptr (not a copied JFJochException) so the dynamic type survives: a
    // critical hardware fault (e.g. PCIeDeviceException) must stay critical when re-thrown, otherwise
    // slicing it to a plain JFJochException would send the state machine to Idle instead of Error.
    std::exception_ptr exception;

    if (receiver != nullptr) {
        // What the detector says only decides how the receiver is ended: it is ended in every case.
        // Empty: the detector finished the collection by itself.
        std::string detector_error;
        const auto det = detector.load();
        if (det) {
            detector_error = WaitForDetectorIdle(*det);
            if (!detector_error.empty()) {
                receiver->Cancel(false);
                // It may be going on with the series, unseen: it is told to stop, and a wrapper that gets
                // no answer repeats this when the detector is back. The outcome is the error in any case.
                StopDetector();
            } else {
                // Whether it went through all its images, was stopped or ended early: the collection is
                // judged by the images the detector took
                receiver->SetDetectorImages(CollectedImages(*det));
                // Cancel() may not have got to the receiver yet, which is through soon after this
                if (cancel_requested)
                    receiver->CancelOnRequest();
                else
                    receiver->Cancel(true); // cancel silently
            }
        }

        try {
            logger.Debug("Wait for receiver done");
            receiver->WaitTillDone();
            // A stream that the stopped detector ended may be through before Cancel() is back from the detector
            if (cancel_requested)
                receiver->CancelOnRequest();
            // The number to judge by is the detector's last word, read when nothing more comes
            if (det)
                receiver->SetDetectorImages(CollectedImages(*det));
            ret.receiver_output = receiver->Stop();

            logger.Info("Receiver efficiency: {} %     Max delay: {}     Compression ratio {}x",
                    static_cast<int>(ret.receiver_output.efficiency * 100.0),
                    ret.receiver_output.status.max_receive_delay.value_or(0),
                    static_cast<int>(std::round(ret.receiver_output.status.compressed_ratio.value_or(1))));

            if (ret.receiver_output.efficiency < 1.0) {
                for (int i = 0; i < ret.receiver_output.received_packets.size(); i++) {
                    if (ret.receiver_output.received_packets[i] != ret.receiver_output.expected_packets[i])
                        logger.Info("    ...   Module: {}     Packets received: {} out of {}", i,
                                    ret.receiver_output.received_packets[i], ret.receiver_output.expected_packets[i]);
                }
            }

            // A writer that broke mid-run (e.g. a lost connection) leaves a truncated file. This is
            // reported to the caller via receiver_output.writer_err (the state machine surfaces it as
            // an error message) - it is not a detector fault, so it does not need re-initialisation.

            logger.Debug("    ... finished with success");
        } catch (const std::exception &e) {
            logger.Error("   ... finished with error {}", e.what());
            exception = std::current_exception();
        }
        // Nothing takes the stream until the next run, also when the receiver ended in error
        if (image_puller)
            image_puller->Suspend();

        // A cancel that could not stop the detector, after the detector had been found idle
        if (detector_error.empty() && cannot_stop_detector)
            detector_error = "Detector could not be stopped";

        // A detector fault must win over an ordinary receiver/writer error: it needs
        // re-initialisation, so the critical exception is raised first. If only the receiver
        // failed, the run can be retried from Idle.
        if (!detector_error.empty())
            throw JFJochCriticalException(detector_error);
    } else {
        logger.Info("No receiver - sleeping for 30 seconds");
        std::this_thread::sleep_for(std::chrono::seconds(30));
        logger.Info("Sleep done");
        ret.receiver_output.efficiency = 1.0f; // nothing was expected, so nothing was lost
    }


    if (exception)
        std::rethrow_exception(exception);

    return ret;
}

void JFJochServices::Cancel() {
    // The detector first: what it sent before it stopped is still received. The receiver is told afterwards, with the
    // number of images the detector took - a collection shorter than asked for is then a cancelled one with nothing
    // missing, whether its stream ended before the cancel got here (DECTRIS) or not.
    cancel_requested = true;
    std::optional<uint64_t> images;
    if (const auto det = detector.load()) {
        // Best effort - if detector cannot be stopped, this is OK, important to still stop receiver
        try {
            det->Stop();
            images = CollectedImages(*det);
            std::this_thread::sleep_for(DETECTOR_STOP_SETTLE);
        } catch (const std::exception &e) {
            logger.Error("Cannot stop detector: {}", e.what());
            cannot_stop_detector = true;
        } catch (...) {
            cannot_stop_detector = true;
        }
    }
    if (receiver != nullptr) {
        receiver->SetDetectorImages(images);
        receiver->CancelOnRequest();
    }
}

JFJochServices &JFJochServices::Receiver(JFJochReceiverService *input) {
    receiver = input;
    return *this;
}

JFJochServices &JFJochServices::TestDetector(std::function<std::unique_ptr<DetectorWrapper>()> input) {
    test_detector = std::move(input);
    return *this;
}

std::optional<JFJochReceiverStatus> JFJochServices::GetReceiverStatus() const {
    if (receiver == nullptr)
        return {};
    return receiver->GetStatus();
}

std::optional<float> JFJochServices::GetReceiverProgress() const {
    if (receiver == nullptr)
        return {};
    return receiver->GetProgress();
}

MultiLinePlot JFJochServices::GetPlots(const PlotRequest &request) {
    if (receiver == nullptr)
        return {};
    return receiver->GetDataProcessingPlot(request);
}

void JFJochServices::GetPlotRaw(std::vector<float> &v, PlotType type, const std::string &roi) {
    if (receiver != nullptr)
        receiver->GetPlotRaw(v, type, roi);
}

void JFJochServices::SetSpotFindingSettings(const SpotFindingSettings &settings) {
    if (receiver)
        receiver->SetSpotFindingSettings(settings);
}

void JFJochServices::Trigger() {
    if (const auto det = detector.load(); det && (receiver != nullptr))
        det->Trigger();
}

std::optional<DetectorStatus> JFJochServices::GetDetectorStatus() const {
    if (const auto det = detector.load())
        return det->GetStatus();
    return {};
}

std::string JFJochServices::GetPreviewJPEG(const PreviewImageSettings &settings, int64_t image_number) const {
    if (receiver != nullptr)
        return receiver->GetJPEGFromBuffer(settings, image_number);
    else
        return {};
}

std::string JFJochServices::GetPreviewTIFF(int64_t image_number) const {
    if (receiver != nullptr)
        return receiver->GetTIFFFromBuffer(image_number);
    else
        return "";
}

void JFJochServices::ConfigureDetector(const DiffractionExperiment &experiment) {
    if (const auto det = detector.load())
        det->Configure(experiment);
}

void JFJochServices::LoadInternalGeneratorImage(const DiffractionExperiment &experiment,
                                                const std::vector<uint16_t> &image,
                                                uint64_t image_number) {
    if (receiver)
        receiver->LoadInternalGeneratorImage(experiment, image, image_number);
}

void JFJochServices::GetXFELPulseID(std::vector<uint64_t> &v) const {
    if (receiver)
        receiver->GetXFELPulseID(v);
}

void JFJochServices::GetXFELEventCode(std::vector<uint64_t> &v) const {
    if (receiver)
        receiver->GetXFELEventCode(v);
}

std::vector<DeviceStatus> JFJochServices::GetDeviceStatus() const {
    std::vector<DeviceStatus> ret;
    if (receiver)
        ret = receiver->GetDeviceStatus();
    return ret;
}

ZMQPreviewSettings JFJochServices::GetPreviewSocketSettings() {
    if (receiver)
        return receiver->GetPreviewSocketSettings();
    return {.enabled = false};
}

ZMQMetadataSettings JFJochServices::GetMetadataSocketSettings() {
    if (receiver)
        return receiver->GetMetadataSocketSettings();
    return {.enabled = false};
}

void JFJochServices::SetPreviewSocketSettings(const ZMQPreviewSettings &input) {
    if (receiver)
        receiver->PreviewSocketSettings(input);
}

void JFJochServices::SetMetadataSocketSettings(const ZMQMetadataSettings &input) {
    if (receiver)
        receiver->MetadataSocketSettings(input);
}

void JFJochServices::GetStartMessageFromBuffer(std::vector<uint8_t> &v) {
    if (receiver)
        return receiver->GetStartMessageFromBuffer(v);
}

bool JFJochServices::GetImageFromBuffer(std::vector<uint8_t> &v, int64_t image_number) {
    if (receiver)
        return receiver->GetImageFromBuffer(v, image_number);
    return false;
}

ImageBufferStatus JFJochServices::GetImageBufferStatus() const {
    if (receiver)
        return receiver->GetImageBufferStatus();
    else return ImageBufferStatus{.total_slots = 0, .available_slots = 0};
}

void JFJochServices::ClearImageBuffer() const {
    if (receiver)
        receiver->ClearImageBuffer();
}

void JFJochServices::ClearResults() const {
    if (receiver)
        receiver->ClearResults();
}

void JFJochServices::ClearRugnuxStatus() const {
    if (receiver)
        receiver->ClearRugnuxStatus();
}

void JFJochServices::LoadDetectorPixelMask(PixelMask &mask) {
    if (const auto det = detector.load())
        det->LoadPixelMask(mask);
}

void JFJochServices::SetupIndexing(const IndexingSettings &input) {
    if (receiver)
        receiver->Indexing(input);
}

void JFJochServices::SetRugnuxLive(const RugnuxLiveSettings &input) {
    if (receiver)
        receiver->RugnuxLive(input.enable, input.model, input.reserved_cpus, input.deadline_s, input.refine_solvent,
                             input.force_still, input.stills_downsample, input.stills_prepass_images);
    rugnux = input;
}

RugnuxLiveSettings JFJochServices::GetRugnuxLive() const {
    return rugnux;
}

RugnuxLiveSnapshot JFJochServices::GetRugnuxStatus() const {
    if (receiver)
        return receiver->GetRugnuxStatus();
    return {};
}

void JFJochServices::SetRugnuxModel(std::shared_ptr<const RugnuxModel> model, int64_t size_bytes) {
    RugnuxLiveSettings s = rugnux;
    s.model = std::move(model);
    s.model_size_bytes = s.model ? size_bytes : 0;
    SetRugnuxLive(s);
    // Before the collection it is for starts, so the run's validation is not the process's first.
    WarmUpModelValidation(s.model, std::thread::hardware_concurrency(), logger);
}


ImagePusherStatus JFJochServices::GetImagePusherStatus() const {
    if (receiver)
        return receiver->GetImagePusherStatus();
    return {
        .pusher_type = ImagePusherType::None,
        .address = {},
        .connected_writers = 0
    };
}
