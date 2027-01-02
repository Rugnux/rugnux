// SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <netinet/in.h>

#include <sls/Detector.h>
#include "../common/DiffractionExperiment.h"
#include "../common/Logger.h"
#include "DetectorWrapper.h"
#include "SLSDetectorRequest.h"

// PSI detectors (JUNGFRAU and EIGER), the only user of the slsDetectorPackage.
//
// Every method may be called from any thread at any time; callers need no lock of their own. Only the destructor
// must not meet a call that is still running. All that follows holds for one object: two wrappers of the same
// detector (the broker makes a new one for every initialization) know nothing of each other.
//
// A module is two servers that know nothing of each other, each doing one request at a time: the control port
// (settings, start) and the stop port (run status, stop, trigger, temperature). The client of the package
// (sls::Detector) serialises nothing and has no timeout. Hence the two kinds of calls:
//
// SLOW - Initialize, Configure, Start, Deactivate: everything that goes through sls::Detector.
//   * One at a time, in the order of arrival (SlowTurn). Nothing else touches `det`.
//   * Each begins with a request of our own to all modules, so that a detector that is off is known within
//     FAST_TIME_LIMIT.
//   * Each has a time limit, counted from when its turn comes (SLOW_TIME_LIMIT, and more for Initialize, which
//     powers the modules one per second). A call still running at its limit is blocked in a request to a module
//     that does not answer: the status thread then shuts down the connections of sls::Detector
//     (SLSShutdownOtherConnections) and the call throws, at most a second or two after the limit.
//
// FAST - GetState, Stop, Trigger, GetStatus, GetCollectedImages:
//   * Requests of our own (SLSRequest) to the stop ports, all modules at the same time, sharing one deadline of
//     FAST_TIME_LIMIT. They take no lock during a request, so they never wait for a slow call, for each other or
//     for a module that is off or hangs (Stop and Trigger then throw at the deadline).
//   * Stop reaches every module that answers, whatever the others do. A detector whose modules all say they are
//     idle gets no stop command.
//   * Stop always wins over a Start: it counts itself (stop_count) before it asks the modules anything, and Start
//     throws, leaving the detector stopped, if the count changed between its call and the end of its own start
//     command - which it then follows by a stop command of its own. This is between a Stop and a Start in
//     progress only: a Stop during Configure or Initialize does not prevent a Start called later.
//   * GetStatus makes no request. It returns what the status thread read last: once a second (STATUS_PERIOD) from
//     the stop ports and, when no slow call is running, from the control ports (chip power, high voltage), which
//     otherwise keep their last values, as do the values of a module that does not answer. The version of the
//     detector server is read once, by Initialize.
//   * The state (GetState, GetStatus) is NOT_CONNECTED when no state read was answered by all modules for
//     NOT_CONNECTED_AFTER; until then it is the last one read. While a slow call runs it is BUSY instead: a module
//     may answer late because of what we asked it to do.
//   * GetCollectedImages is the one that asks the control ports. A module busy there with a slow call (only
//     Initialize has requests of a second or more) answers late: then, as for a module that is off, it throws at
//     the deadline. The count means something only after a collection ended or was stopped: after Initialize it
//     is still that of the collection before, and during a Start it is undefined.
//
// Initialize may be called again at any time, also after the detector was switched off, a module restarted or
// a slow call timed out: it stops the modules by requests of its own, unless all are idle, and rebuilds what
// sls::Detector knows of them.
class SLSDetectorWrapper : public DetectorWrapper {
    // What Initialize found; replaced as a whole, never changed
    struct Modules {
        DetectorType det_type = DetectorType::JUNGFRAU;
        std::vector<std::string> hostname;     // "name" or "name:port", as given
        std::vector<sockaddr_in> control_port;
        std::vector<sockaddr_in> stop_port;
        // Inactive half-modules (empty hostname) are unknown to the slsDetectorPackage, but keep
        // their place in the logical (Jungfraujoch) numbering, so geometry and UDP ports of the
        // other modules do not change.
        std::vector<int> sls_to_logical; // logical index of each module known to the slsDetectorPackage
        int n_logical_units = 0;         // modules (JUNGFRAU) or half-modules (EIGER), with inactive ones
        std::string server_version;
        [[nodiscard]] size_t size() const { return hostname.size(); }
    };

    Logger logger{"SLSDetectorWrapper"};

    sls::Detector det; // only by the owner of a SlowTurn

    // Queue of the slow calls
    std::mutex slow_mutex;
    std::condition_variable slow_cv;
    uint64_t slow_arrived = 0;  // slow calls so far
    uint64_t slow_finished = 0; // the call with this number has its turn
    std::optional<std::chrono::steady_clock::time_point> slow_limit; // of the running call
    bool slow_timed_out = false;                                     // its connections were shut down
    std::atomic<bool> slow_call_running{false};                      // not the turn of the status thread

    // The turn of a slow call in the queue, given back when the object goes
    class SlowTurn {
        SLSDetectorWrapper &wrapper;
        bool owns;
    public:
        SlowTurn(SLSDetectorWrapper &wrapper, std::chrono::seconds time_limit);
        SlowTurn(SLSDetectorWrapper &wrapper, std::try_to_lock_t);
        ~SlowTurn();
        SlowTurn(const SlowTurn &) = delete;
        SlowTurn &operator=(const SlowTurn &) = delete;
        [[nodiscard]] bool Owns() const { return owns; }
        [[nodiscard]] bool TimedOut() const;
    };

    std::atomic<uint64_t> stop_count{0};
    std::atomic<int64_t> frames_per_image{1}; // of the collection started last (summation)

    // Never held during a request to the detector
    mutable std::mutex mutex;
    std::shared_ptr<const Modules> modules; // empty before Initialize
    DetectorStatus status{.detector_state = DetectorState::NOT_CONNECTED};
    mutable DetectorState last_state = DetectorState::NOT_CONNECTED; // the last state read that all modules answered
    mutable std::optional<std::chrono::steady_clock::time_point> last_state_time;
    std::vector<int> power_chip;  // as read last, per module
    std::vector<char> sync_master; // as read last, per module: master of synchronized modules

    std::mutex refresh_mutex; // one RefreshStatus() at a time
    std::mutex status_thread_mutex;
    std::condition_variable_any status_thread_cv;
    std::jthread status_thread; // the last member: it ends before anything it uses is gone

    template <class F> void Slow(const char *name, std::chrono::seconds time_limit, F f);
    void CheckSlowTimeLimit();

    [[nodiscard]] std::shared_ptr<const Modules> GetModules() const;
    [[nodiscard]] std::shared_ptr<const Modules> GetModulesOrThrow() const;
    [[nodiscard]] std::pair<std::vector<size_t>, std::vector<size_t>> MastersAndOthers(const Modules &m) const;
    [[nodiscard]] DetectorState ReadState(const Modules &m, SLSDeadline deadline) const;
    [[nodiscard]] DetectorState StateToReport(DetectorState read) const;
    void StopModules(const Modules &m, bool also_if_idle = false) const;
    void RefreshStatus(bool in_slow_call);
public:
    SLSDetectorWrapper();
    [[nodiscard]] DetectorState GetState() const override;
    void Initialize(DiffractionExperiment& experiment,
                    const std::vector<AcquisitionDeviceNetConfig>& net_config) override;
    void Configure(const DiffractionExperiment& experiment) override;
    void Start(const DiffractionExperiment& experiment) override;
    void Stop() override;
    void Trigger() override;
    void Deactivate() override;
    void LoadPixelMask(PixelMask &mask) override;
    DetectorStatus GetStatus() const override;
    std::optional<uint64_t> GetCollectedImages() const override;
};
