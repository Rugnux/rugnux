// SPDX-FileCopyrightText: 2025 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <atomic>
#include <condition_variable>
#include <optional>
#include <thread>

#include "DetectorWrapper.h"
#include "DectrisSimplonClient.h"
#include "../common/Logger.h"

// A DECTRIS detector, controlled through its SIMPLON interface.
//
// Every method may be called from any thread at any time; the caller needs no lock of its own.
//
// SLOW calls change the detector or read much from it: Initialize, Configure, Start, Deactivate,
// LoadPixelMask. They run one at a time, in the order they were called (SlowCall). Each starts with a
// read of the detector state and fails if the detector does not answer or is not idle; each request
// has a deadline of its own (SimplonDeadlines), so a call fails at the latest one deadline after the
// detector went away.
//
// FAST calls never wait for a slow one and make at most one request, on another connection:
//   GetState, GetStatus    no request: the snapshot (below)
//   Stop                   disarm; fails after 2 s without an answer
//   GetErrorDescription    the detector's list of errors; 1 s
//   Trigger                answered at once with an external trigger (refused); see below for the internal one
//
// Snapshot. A thread of the wrapper reads the detector state once a second, and every 0.1 s while the
// detector is armed or busy, so that the end of a series is seen as fast as by asking. A slow call
// reads the state before it returns: the snapshot is never older than the last slow call. The state
// is NOT_CONNECTED when no read was answered for NOT_CONNECTED_AFTER (3 s: one read without an
// answer changes nothing, two or three in a row do), and before the first Initialize. While a slow
// call runs it is BUSY instead: a read can wait for the detector to finish what we asked it to do.
// The version of the detector software is read once, by Initialize.
//
// Stop wins. A Stop that comes while a Start is running or waiting for its turn makes that Start
// fail, and the detector is disarmed when both have returned: Start looks for a Stop before it arms
// and again after, and then disarms itself, whichever of the two commands the detector took first.
// Stop of a detector that is not armed does nothing. A Stop that the detector did not answer fails,
// and is repeated by the status thread as soon as the detector answers again: a detector that hung
// in a series does not go on with it. The repeated stop is for that series only: it is dropped if
// the detector is found not armed, by the status thread or by a slow call, so a series started
// after it is never stopped by it.
//
// Trigger. With the internal trigger the detector answers the command only when the images of that
// trigger are taken, and Trigger() returns then: its caller knows when to send the next one. It
// holds nothing that another call needs. It ends before the images are taken when Stop is called
// (the detector answers a trigger as soon as it is disarmed; if the disarm is not answered, the
// wait is given up), and with an error when the detector does not answer anything for
// NOT_CONNECTED_AFTER; at the latest SimplonDeadlines::trigger_margin after the time of the images.
// A second Trigger() while one is waiting is refused at once, as the detector would.
//
// Initialize, by the state the detector is found in:
//   no answer                    fails, "Detector not connected"
//   ready, acquire               left armed by someone: disarmed, then as idle
//   na, error                    the initialize command, then as idle
//   initialize, configure, test  fails, "Detector busy"
//   idle                         stream and compression settings written, geometry and version read
// So a detector that was switched off, restarted or left armed needs only a new Initialize.
class DectrisDetectorWrapper : public DetectorWrapper {
    constexpr static std::chrono::milliseconds STATUS_PERIOD{1000};
    constexpr static std::chrono::milliseconds STATUS_PERIOD_ACTIVE{100};
    constexpr static std::chrono::milliseconds NOT_CONNECTED_AFTER{3000};

    const uint16_t port;
    const SimplonDeadlines deadlines;
    mutable Logger logger{"DectrisDetectorWrapper"};

    // Replaced by Initialize; whoever uses it takes a copy of the pointer first
    std::atomic<std::shared_ptr<DectrisSimplonClient>> simplon;

    // The queue of the slow calls. The mutex guards the two numbers only, never a request.
    class SlowCall;
    mutable std::mutex slow_mutex;
    std::condition_variable slow_cv;
    uint64_t slow_calls_arrived = 0;
    uint64_t slow_calls_done = 0;

    std::atomic<uint64_t> stops = 0;
    std::atomic<bool> stop_not_answered = false;

    // The snapshot. read_mutex is held over a read of the state and the storing of it, so that the
    // states are stored in the order they were read; snapshot_mutex guards the values only.
    std::mutex read_mutex;
    mutable std::mutex snapshot_mutex;
    SimplonState state = SimplonState::Idle;
    std::optional<std::chrono::steady_clock::time_point> last_answer;
    std::string software_version;

    std::atomic<std::chrono::milliseconds> series_time{}; // the images of one trigger, as Start was told

    std::jthread status_thread; // last member: it uses the ones above

    void StatusThread(std::stop_token stop);
    SimplonState ReadState();
    bool Answers() const;
    void ReadStateIdle();
    void RepeatStop();
public:
    // Port and deadlines are other than the default only in tests
    explicit DectrisDetectorWrapper(uint16_t simplon_port = 80, const SimplonDeadlines &deadlines = {});
    ~DectrisDetectorWrapper() override;

    void Initialize(DiffractionExperiment &experiment,
                    const std::vector<AcquisitionDeviceNetConfig> &net_config) override;

    void Configure(const DiffractionExperiment &experiment) override;
    void Start(const DiffractionExperiment &experiment) override;
    void Stop() override;
    void Trigger() override;
    void Deactivate() override;

    void LoadPixelMask(PixelMask &mask) override;

    DetectorState GetState() const override;
    DetectorStatus GetStatus() const override;
    std::string GetErrorDescription() const override;
};
