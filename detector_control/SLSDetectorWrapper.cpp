// SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <algorithm>
#include <map>
#include <thread>

#include <netdb.h>

#include <sls/Version.h>
#include <sls/sls_detector_funcs.h>

#include "../common/JFJochException.h"
#include "../common/Definitions.h"
#include "SLSDetectorWrapper.h"

using namespace std::chrono_literals;

namespace {
    constexpr uint64_t BASE_DETECTOR_MAC = 0xAABBCCDDEE10;

    // Reported as temperature / high voltage of an inactive half-module
    constexpr int64_t INACTIVE_MODULE_PLACEHOLDER = -1;

    // See SLSDetectorWrapper.h. A healthy module answers a request of a fast call in about a millisecond.
    constexpr auto FAST_TIME_LIMIT = 1000ms;
    constexpr auto SLOW_TIME_LIMIT = 30s;
    // The package switches the chips on one module per second, and a module takes seconds to apply its network
    // configuration or to load its trim bits
    constexpr auto INITIALIZE_TIME_LIMIT = 60s;
    constexpr auto INITIALIZE_TIME_LIMIT_PER_MODULE = 5s;
    constexpr auto STATUS_PERIOD = 1s;
    // A module may answer a state read late (a real EIGER reads its state under a lock that its control port holds
    // during long operations): the detector is NOT_CONNECTED only when no read was answered for this long
    constexpr auto NOT_CONNECTED_AFTER = 3s;
    constexpr auto SLOW_TIME_LIMIT_CHECK_PERIOD = 100ms;

    SLSDeadline FastDeadline() {
        return std::chrono::steady_clock::now() + FAST_TIME_LIMIT;
    }

    // Name and control port of a module given as "name" or "name:port"
    std::pair<std::string, int> HostAndPort(const std::string &hostname) {
        const auto colon = hostname.find(':');
        const int port = (colon == std::string::npos) ? DEFAULT_TCP_CNTRL_PORTNO : std::stoi(hostname.substr(colon + 1));
        return {hostname.substr(0, colon), port};
    }

    // Address of the control port of a module; the stop port is the next one
    sockaddr_in ControlPort(const std::string &hostname) {
        const auto [name, port] = HostAndPort(hostname);
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *result = nullptr;
        if (getaddrinfo(name.c_str(), nullptr, &hints, &result) != 0)
            throw JFJochException(JFJochExceptionCategory::Detector, "Unknown detector module hostname " + name);
        sockaddr_in address = *reinterpret_cast<const sockaddr_in *>(result->ai_addr);
        freeaddrinfo(result);
        address.sin_port = htons(port);
        return address;
    }

    // Are the modules the package remembers the ones in `hostname`? getHostname() gives the names without
    // their ports, so modules that differ only in the port (virtual detector servers) need both.
    bool SameModules(const sls::Detector &det, const std::vector<std::string> &hostname) {
        const auto known_name = det.getHostname();
        const auto known_port = det.getControlPort();
        if (known_name.size() != hostname.size())
            return false;
        for (size_t i = 0; i < hostname.size(); i++) {
            if (HostAndPort(hostname[i]) != std::pair<std::string, int>(known_name[i], known_port[i]))
                return false;
        }
        return true;
    }

    std::vector<size_t> AllModules(size_t n) {
        std::vector<size_t> all(n);
        for (size_t i = 0; i < n; i++)
            all[i] = i;
        return all;
    }

    // f(i) for every module i in `which`, all at the same time. Returns what they threw; empty if nothing.
    template <class F>
    std::string InParallel(const std::vector<size_t> &which, F f) {
        std::vector<std::string> error(which.size());
        auto run = [&](size_t k) {
            try {
                f(which[k]);
            } catch (const std::exception &e) {
                error[k] = e.what();
            }
        };
        {
            std::vector<std::jthread> threads;
            for (size_t k = 1; k < which.size(); k++) {
                try {
                    threads.emplace_back(run, k);
                } catch (const std::system_error &) {
                    run(k); // no thread to be had: one after the other
                }
            }
            if (!which.empty())
                run(0);
        }
        std::string all;
        for (const auto &e : error) {
            if (!e.empty())
                all += (all.empty() ? "" : "; ") + e;
        }
        return all;
    }

    DetectorState CombineRunStatus(const std::vector<slsDetectorDefs::runStatus> &status) {
        using enum slsDetectorDefs::runStatus;
        if (std::ranges::count(status, ERROR) > 0)
            return DetectorState::ERROR;
        if (std::ranges::all_of(status, [](auto s) { return s == IDLE || s == STOPPED || s == RUN_FINISHED; }))
            return DetectorState::IDLE;
        if (std::ranges::all_of(status, [](auto s) { return s == WAITING; }))
            return DetectorState::WAITING;
        return DetectorState::BUSY;
    }
}

SLSDetectorWrapper::SLSDetectorWrapper() {
    logger.Info("SLS detector package {}", det.getPackageVersion());

    status_thread = std::jthread([this](std::stop_token stop) {
        auto next_refresh = std::chrono::steady_clock::now();
        std::string last_error;
        while (!stop.stop_requested()) {
            // Whatever goes wrong here (e.g. the process is out of memory or file descriptors) must not end the
            // process: the next round may work again
            try {
                CheckSlowTimeLimit();
                if (std::chrono::steady_clock::now() >= next_refresh) {
                    next_refresh = std::chrono::steady_clock::now() + STATUS_PERIOD;
                    RefreshStatus(false);
                }
                last_error.clear();
            } catch (const std::exception &e) {
                if (last_error != e.what())
                    logger.Error("Detector status thread: {}", e.what());
                last_error = e.what();
            } catch (...) {}
            std::unique_lock ul(status_thread_mutex);
            status_thread_cv.wait_for(ul, stop, SLOW_TIME_LIMIT_CHECK_PERIOD, [] { return false; });
        }
    });
}

// --- Slow calls --------------------------------------------------------------------------------------------------

// The turn of a slow call: waits until all slow calls that came before are done
SLSDetectorWrapper::SlowTurn::SlowTurn(SLSDetectorWrapper &in_wrapper, std::chrono::seconds time_limit)
        : wrapper(in_wrapper), owns(true) {
    std::unique_lock ul(wrapper.slow_mutex);
    const uint64_t my_turn = wrapper.slow_arrived++;
    wrapper.slow_cv.wait(ul, [&] { return wrapper.slow_finished == my_turn; });
    wrapper.slow_limit = std::chrono::steady_clock::now() + time_limit;
    wrapper.slow_call_running = true;
}

// The turn of the status thread: only if no slow call is running or waiting, and with no time limit
SLSDetectorWrapper::SlowTurn::SlowTurn(SLSDetectorWrapper &in_wrapper, std::try_to_lock_t) : wrapper(in_wrapper) {
    std::unique_lock ul(wrapper.slow_mutex);
    owns = (wrapper.slow_finished == wrapper.slow_arrived);
    if (owns)
        wrapper.slow_arrived++;
}

SLSDetectorWrapper::SlowTurn::~SlowTurn() {
    if (!owns)
        return;
    std::unique_lock ul(wrapper.slow_mutex);
    wrapper.slow_limit.reset();
    wrapper.slow_timed_out = false;
    wrapper.slow_call_running = false;
    wrapper.slow_finished++;
    wrapper.slow_cv.notify_all();
}

// Was the call ended by its time limit?
bool SLSDetectorWrapper::SlowTurn::TimedOut() const {
    std::unique_lock ul(wrapper.slow_mutex);
    return wrapper.slow_timed_out;
}

template <class F>
void SLSDetectorWrapper::Slow(const char *name, std::chrono::seconds time_limit, F f) {
    logger.Info("{}", name);
    SlowTurn turn(*this, time_limit);
    try {
        f();
    } catch (const std::exception &e) {
        logger.ErrorException(e);
        if (turn.TimedOut())
            throw JFJochException(JFJochExceptionCategory::Detector,
                                  std::string(name) + ": detector did not answer within "
                                  + std::to_string(time_limit.count()) + " s (" + e.what() + ")");
        if (dynamic_cast<const JFJochException *>(&e))
            throw; // already categorised (incl. critical detector error) - keep its type
        throw JFJochException(JFJochExceptionCategory::Detector, e.what());
    }
    logger.Info("   ... done");
}

// Called by the status thread. slow_mutex is held throughout, so the slow call whose connections are shut down is
// the one that is over its limit, and not the next one.
void SLSDetectorWrapper::CheckSlowTimeLimit() {
    std::unique_lock ul(slow_mutex);
    if (!slow_limit || std::chrono::steady_clock::now() < *slow_limit)
        return;
    const auto m = GetModules();
    if (!m)
        return;
    if (!slow_timed_out)
        logger.Error("Detector operation over its time limit: closing its connections to the detector");
    slow_timed_out = true;

    auto servers = m->control_port;
    servers.insert(servers.end(), m->stop_port.begin(), m->stop_port.end());
    SLSShutdownOtherConnections(servers);
}

// --- Requests of our own (see SLSDetectorRequest.h) -------------------------------------------------------------

std::shared_ptr<const SLSDetectorWrapper::Modules> SLSDetectorWrapper::GetModules() const {
    std::unique_lock ul(mutex);
    return modules;
}

std::shared_ptr<const SLSDetectorWrapper::Modules> SLSDetectorWrapper::GetModulesOrThrow() const {
    auto m = GetModules();
    if (!m)
        throw JFJochException(JFJochExceptionCategory::Detector, "Detector not initialized");
    return m;
}

// Masters of synchronized modules, and all the other modules
std::pair<std::vector<size_t>, std::vector<size_t>> SLSDetectorWrapper::MastersAndOthers(const Modules &m) const {
    std::pair<std::vector<size_t>, std::vector<size_t>> ret;
    std::unique_lock ul(mutex);
    for (size_t i = 0; i < m.size(); i++)
        ((modules.get() == &m && sync_master[i]) ? ret.first : ret.second).push_back(i);
    return ret;
}

DetectorState SLSDetectorWrapper::ReadState(const Modules &m, SLSDeadline deadline) const {
    std::vector<slsDetectorDefs::runStatus> run_status(m.size());
    const auto error = InParallel(AllModules(m.size()), [&](size_t i) {
        run_status[i] = SLSRequest<slsDetectorDefs::runStatus>(m.stop_port[i], F_GET_RUN_STATUS, deadline);
    });
    return error.empty() ? CombineRunStatus(run_status) : DetectorState::NOT_CONNECTED;
}

// What GetState and GetStatus say after a state read: a read that was not answered counts only after
// NOT_CONNECTED_AFTER, and not at all while a slow call of ours keeps the modules busy.
DetectorState SLSDetectorWrapper::StateToReport(DetectorState read) const {
    std::unique_lock ul(mutex);
    if (read != DetectorState::NOT_CONNECTED) {
        last_state = read;
        last_state_time = std::chrono::steady_clock::now();
        return read;
    }
    if (last_state_time && (std::chrono::steady_clock::now() - *last_state_time <= NOT_CONNECTED_AFTER))
        return last_state;
    return slow_call_running ? DetectorState::BUSY : DetectorState::NOT_CONNECTED;
}

// Stops the modules, and returns when all of them are idle. A detector that says it is idle gets no stop command,
// unless `also_if_idle`: the command is not a light one for a module (an EIGER resets its front end). If one module
// does not answer or is not idle, all get it, whatever the others do. Throws if a module does not answer, is in
// error state or does not stop by the deadline.
void SLSDetectorWrapper::StopModules(const Modules &m, bool also_if_idle) const {
    // The time is shared so that a module that does not answer cannot keep the stop from the others: a quarter
    // for the state, a quarter for the master, the rest for all the others and for seeing them idle
    const auto deadline = FastDeadline();
    if (!also_if_idle && ReadState(m, deadline - 3 * FAST_TIME_LIMIT / 4) == DetectorState::IDLE)
        return;

    const auto [masters, others] = MastersAndOthers(m);

    while (true) {
        // As the package does it: the master of synchronized modules first, so that all modules end with the same
        // frame.
        const auto master_deadline = std::min(deadline, std::chrono::steady_clock::now() + FAST_TIME_LIMIT / 4);
        auto error = InParallel(masters, [&](size_t i) {
            SLSRequest(m.stop_port[i], F_STOP_ACQUISITION, nullptr, 0, nullptr, 0, master_deadline);
        });
        const auto error_others = InParallel(others, [&](size_t i) {
            SLSRequest(m.stop_port[i], F_STOP_ACQUISITION, nullptr, 0, nullptr, 0, deadline);
        });
        if (!error.empty() || !error_others.empty())
            throw JFJochException(JFJochExceptionCategory::Detector,
                                  "Detector not stopped: " + error + (error.empty() ? "" : "; ") + error_others);

        switch (ReadState(m, deadline)) {
            case DetectorState::IDLE:
                return;
            case DetectorState::ERROR:
                throw JFJochCriticalException("Detector in error state");
            case DetectorState::NOT_CONNECTED:
                throw JFJochException(JFJochExceptionCategory::Detector, "Detector does not answer");
            default:
                break;
        }
        // A module may need a moment, and the package also repeats the stop (see sls::Detector::stopDetector)
        if (std::chrono::steady_clock::now() + 10ms >= deadline)
            throw JFJochException(JFJochExceptionCategory::Detector, "Detector busy and cannot be stopped");
        std::this_thread::sleep_for(10ms);
    }
}

DetectorState SLSDetectorWrapper::GetState() const {
    const auto m = GetModules();
    return m ? StateToReport(ReadState(*m, FastDeadline())) : DetectorState::NOT_CONNECTED;
}

void SLSDetectorWrapper::Stop() {
    logger.Info("Stop");
    ++stop_count; // before anything is sent - see Start()
    if (const auto m = GetModules())
        StopModules(*m);
    logger.Info("   ... done");
}

void SLSDetectorWrapper::Trigger() {
    logger.Info("Trigger");
    const auto m = GetModulesOrThrow();
    const auto deadline = FastDeadline();
    const auto [masters, others] = MastersAndOthers(*m);
    const int block = 0; // do not wait for the frames
    auto trigger = [&](size_t i) {
        SLSRequest(m->stop_port[i], F_SOFTWARE_TRIGGER, &block, sizeof(block), nullptr, 0, deadline);
    };
    // As the package does it: the master of synchronized modules last
    auto error = InParallel(others, trigger);
    if (error.empty())
        error = InParallel(masters, trigger);
    if (!error.empty())
        throw JFJochException(JFJochExceptionCategory::Detector, "Trigger failed: " + error);
    logger.Info("   ... done");
}

DetectorStatus SLSDetectorWrapper::GetStatus() const {
    std::unique_lock ul(mutex);
    return status;
}

// The frame number a module would give its next frame, less the one the collection started with. A storage cell is a
// frame of its own. Modules that went through all their frames, and synchronized ones that were stopped, agree on
// it. Modules running on their own do not stop on the same frame: the count is then of the module that got least
// far, i.e. the images that are complete - the frames beyond it were never sent by some module, and counting them
// would report as lost what the detector did not take. (Our stop leaves the frame numbers of the modules as they
// are; the package's stopDetector() would make them all equal.)
std::optional<uint64_t> SLSDetectorWrapper::GetCollectedImages() const {
    const auto m = GetModules();
    if (!m)
        return {};
    const auto deadline = FastDeadline();
    std::vector<uint64_t> next_frame(m->size());
    const auto error = InParallel(AllModules(m->size()), [&](size_t i) {
        next_frame[i] = SLSRequest<uint64_t>(m->control_port[i], F_GET_NEXT_FRAME_NUMBER, deadline);
    });
    if (!error.empty())
        throw JFJochException(JFJochExceptionCategory::Detector, error);
    const uint64_t first_to_come = std::ranges::min(next_frame);
    return (first_to_come > 0 ? first_to_come - 1 : 0) / frames_per_image;
}

// Reads the detector and replaces `status`. Chip power and high voltage are on the control port, where a request
// waits until the module is done with the one of a slow call; they are read if the caller is the slow call
// (in_slow_call), or if none is running or waiting, which is then held back until the modules have answered.
void SLSDetectorWrapper::RefreshStatus(bool in_slow_call) {
    std::unique_lock refresh_ul(refresh_mutex);
    const auto m = GetModules();
    if (!m)
        return;

    const bool jungfrau = (m->det_type == DetectorType::JUNGFRAU);
    struct ModuleValues {
        bool stop_port_answered = false;
        bool control_port_answered = false;
        slsDetectorDefs::runStatus run_status = slsDetectorDefs::runStatus::ERROR;
        int temperature_fpga = 0;
        int64_t triggers_left = 0;
        bool sync_master = false;
        int power_chip = 0;
        int high_voltage = 0;
    };
    std::vector<ModuleValues> values(m->size());

    auto deadline = FastDeadline();
    auto error = InParallel(AllModules(m->size()), [&](size_t i) {
        auto &v = values[i];
        const auto &server = m->stop_port[i];
        v.run_status = SLSRequest<slsDetectorDefs::runStatus>(server, F_GET_RUN_STATUS, deadline);
        const int temperature = slsDetectorDefs::TEMPERATURE_FPGA;
        v.temperature_fpga = SLSRequest<int>(server, F_GET_ADC, temperature, deadline) / 1000; // m°C
        if (jungfrau) {
            v.triggers_left = SLSRequest<int64_t>(server, F_GET_TRIGGERS_LEFT, deadline);
            v.sync_master = (m->size() > 1) && SLSRequest<int>(server, F_GET_SYNCHRONIZATION, deadline)
                            && SLSRequest<int>(server, F_GET_MASTER, deadline);
        }
        v.stop_port_answered = true;
    });

    // Not if a module is away: the state is not held back by a second deadline
    std::optional<SlowTurn> turn;
    if (error.empty() && !in_slow_call)
        turn.emplace(*this, std::try_to_lock);
    const bool control_port = error.empty() && (in_slow_call || turn->Owns());
    if (control_port) {
        deadline = FastDeadline();
        const auto error_control = InParallel(AllModules(m->size()), [&](size_t i) {
            auto &v = values[i];
            const auto &server = m->control_port[i];
            if (jungfrau)
                v.power_chip = SLSRequest<int>(server, F_POWER_CHIP, static_cast<int>(GET_FLAG), deadline);
            const int high_voltage[] = {slsDetectorDefs::HIGH_VOLTAGE, 0 /* not in mV */, GET_FLAG};
            v.high_voltage = SLSRequest<int>(server, F_SET_DAC, high_voltage, deadline);
            v.control_port_answered = true;
        });
        if (!error_control.empty())
            error += (error.empty() ? "" : "; ") + error_control;
    }

    turn.reset();

    std::vector<slsDetectorDefs::runStatus> run_status;
    for (const auto &v : values)
        run_status.push_back(v.run_status);
    const auto state = StateToReport(error.empty() ? CombineRunStatus(run_status) : DetectorState::NOT_CONNECTED);

    std::unique_lock ul(mutex);
    if (modules != m)
        return; // Initialize was faster

    int64_t triggers_left = 0;
    for (size_t i = 0; i < m->size(); i++) {
        const auto &v = values[i];
        const int logical = m->sls_to_logical[i];
        if (v.stop_port_answered) {
            status.temperature_fpga_degC[logical] = v.temperature_fpga;
            triggers_left = std::max(triggers_left, v.triggers_left);
            sync_master[i] = v.sync_master;
        }
        if (v.control_port_answered) {
            status.high_voltage_V[logical] = v.high_voltage;
            power_chip[i] = v.power_chip;
        }
    }

    const auto previous_state = status.detector_state;
    status.detector_state = state;
    if (error.empty())
        status.remaining_triggers = jungfrau ? triggers_left : -1;

    if (!jungfrau || std::ranges::all_of(power_chip, [](int p) { return p != 0; }))
        status.power_state = DetectorPowerState::ON;
    else if (std::ranges::all_of(power_chip, [](int p) { return p == 0; }))
        status.power_state = DetectorPowerState::OFF;
    else
        status.power_state = DetectorPowerState::PARTIAL;

    if (status.detector_state == DetectorState::NOT_CONNECTED && previous_state != DetectorState::NOT_CONNECTED)
        logger.Warning("Detector does not answer: {}", error);
    else if (status.detector_state != DetectorState::NOT_CONNECTED && previous_state == DetectorState::NOT_CONNECTED)
        logger.Info("Detector answers");
}

// --- Slow calls: all that goes through sls::Detector ------------------------------------------------------------

void SLSDetectorWrapper::Initialize(DiffractionExperiment& experiment,
                                    const std::vector<AcquisitionDeviceNetConfig>& net_config) {
    // One hostname per module for JUNGFRAU, per half-module for EIGER (2 * module + half);
    // DetectorSetup has checked their number. An empty one marks an inactive half-module.
    const auto module_hostname = experiment.GetDetectorModuleHostname();

    Slow("Initialize", INITIALIZE_TIME_LIMIT + INITIALIZE_TIME_LIMIT_PER_MODULE * module_hostname.size(), [&] {
        logger.Info("Initialize detector {}", experiment.GetDetectorSetup().GetDescription());

        auto new_modules = std::make_shared<Modules>();
        new_modules->det_type = experiment.GetDetectorSetup().GetDetectorType();
        new_modules->n_logical_units = static_cast<int>(module_hostname.size());

        std::vector<std::string> &active_hostname = new_modules->hostname;
        std::vector<int> logical_to_sls(module_hostname.size(), -1); // -1 if inactive
        for (int k = 0; k < module_hostname.size(); k++) {
            if (module_hostname[k].empty()) {
                logger.Info("Logical half-module {} is inactive (empty hostname) - excluded from detector", k);
            } else {
                logical_to_sls[k] = static_cast<int>(active_hostname.size());
                active_hostname.push_back(module_hostname[k]);
                new_modules->sls_to_logical.push_back(k);
            }
        }

        if (active_hostname.empty())
            throw JFJochException(JFJochExceptionCategory::Detector,
                                  "No active module hostname provided");

        for (const auto &hostname : active_hostname) {
            new_modules->control_port.push_back(ControlPort(hostname));
            new_modules->stop_port.push_back(new_modules->control_port.back());
            new_modules->stop_port.back().sin_port = htons(HostAndPort(hostname).second + 1);
        }

        // Version of the detector servers: this request is the same in all versions of the package, which refuses
        // another major version too, but does not say what to do about it. It also shows, within FAST_TIME_LIMIT,
        // whether all modules are there.
        const auto sls_version = experiment.GetDetectorSetup().GetSLSDetectorVersion();
        std::vector<std::string> server_version(active_hostname.size());
        const auto version_deadline = FastDeadline();
        const auto error = InParallel(AllModules(active_hostname.size()), [&](size_t i) {
            char reply[MAX_STR_LENGTH + 1] = {};
            SLSRequest(new_modules->control_port[i], F_GET_SERVER_VERSION, nullptr, 0, reply, MAX_STR_LENGTH,
                       version_deadline);
            const sls::Version version(reply);
            if (version.hasSemanticVersioning() && (version.getMajorVersion() != sls_version))
                throw std::runtime_error("Detector server on " + active_hostname[i] + " has version " + version.concise()
                                         + ", but sls_detector_version is " + std::to_string(sls_version)
                                         + ". Set \"sls_detector_version\": " + std::to_string(version.getMajorVersion())
                                         + " for this detector in the broker configuration");
            server_version[i] = version.concise();
        });
        if (!error.empty())
            throw JFJochException(JFJochExceptionCategory::Detector, error);
        new_modules->server_version = std::ranges::count(server_version, server_version[0]) == server_version.size()
                                      ? server_version[0] : "mixed";

        // From here on the fast calls and the status thread talk to these modules
        const std::shared_ptr<const Modules> m = new_modules;
        {
            std::unique_lock ul(mutex);
            modules = m;
            status = DetectorStatus{
                .temperature_fpga_degC = std::vector<int64_t>(m->n_logical_units, INACTIVE_MODULE_PLACEHOLDER),
                .high_voltage_V = std::vector<int64_t>(m->n_logical_units, INACTIVE_MODULE_PLACEHOLDER),
                .detector_state = DetectorState::NOT_CONNECTED,
                .power_state = DetectorPowerState::OFF,
                .detector_server_version = m->server_version,
                .remaining_triggers = 0
            };
            power_chip.assign(m->size(), 0);
            sync_master.assign(m->size(), 0);
            last_state_time.reset();
        }

        // setHostname() fails for a running module (e.g. after a crash of the broker), and sls::Detector cannot stop
        // modules one of which was restarted since. All modules are stopped unless all say they are idle. Throws if
        // a module is in error state.
        StopModules(*m);

        // The package remembers the modules of the previous run in shared memory.
        bool network_cleared = false;
        if (!det.empty() && SameModules(det, active_hostname)) {
            // JUNGFRAU: a module applies its network configuration, which takes 2 s, at each change that leaves
            // it complete, and setHostname() makes one in each module, one after the other. So make it incomplete
            // first: with one interface a module forgets the settings of the second one. A module restarted
            // since has no destination, and would refuse this before setHostname().
            if (m->det_type == DetectorType::JUNGFRAU && !det.getDestinationUDPIP().any(sls::IpAddr())) {
                det.setNumberofUDPInterfaces(1);
                det.setNumberofUDPInterfaces(2);
                network_cleared = true;
            }
        }

        det.setHostname(active_hostname);

        auto mod_cfg = experiment.GetDetectorModuleConfig(net_config);

        if (m->det_type == DetectorType::JUNGFRAU) {
            if (active_hostname.size() != module_hostname.size())
                throw JFJochException(JFJochExceptionCategory::Detector,
                                      "Inactive modules are not supported for JUNGFRAU");

            if (!network_cleared)
                det.setNumberofUDPInterfaces(1);
            det.setNumberofUDPInterfaces(2);

            // The network configuration is incomplete now, and nothing in this loop may complete it: the last
            // value comes after the loop, for many modules in one call, which the package sends in parallel.
            for (int i = 0; i < mod_cfg.size(); i++) {
                logger.Info("Configure network for module {}", i);

                auto &cfg = mod_cfg[i];

                det.setSourceUDPIP(sls::IpAddr(cfg.ipv4_src_addr_1), {i});
                det.setSourceUDPMAC(sls::MacAddr(BASE_DETECTOR_MAC + i * 2), {i});

                det.setDestinationUDPPort(16384 + (cfg.data_stream<<8) + cfg.module_id_in_data_stream * 2, i);
                det.setDestinationUDPIP(sls::IpAddr(cfg.ipv4_dest_addr_1), {i});
                det.setDestinationUDPMAC(sls::MacAddr(cfg.mac_addr_dest_1), {i});

                if (experiment.GetUDPInterfaceCount() == 2) {
                    det.setSourceUDPIP2(sls::IpAddr(cfg.ipv4_src_addr_2), {i});
                    det.setSourceUDPMAC2(sls::MacAddr(BASE_DETECTOR_MAC + i * 2 + 1), {i});
                    det.setDestinationUDPPort2(16384 + (cfg.data_stream<<8) + cfg.module_id_in_data_stream * 2 + 1, i);
                    det.setDestinationUDPIP2(sls::IpAddr(cfg.ipv4_dest_addr_2), {i});
                }
            }

            if (experiment.GetUDPInterfaceCount() == 2) {
                // The same for all modules of a data stream
                std::map<std::string, std::vector<int>> modules_by_mac;
                for (int i = 0; i < mod_cfg.size(); i++)
                    modules_by_mac[mod_cfg[i].mac_addr_dest_2].push_back(i);
                for (const auto &[mac, modules] : modules_by_mac)
                    det.setDestinationUDPMAC2(sls::MacAddr(mac), modules);
            } else {
                det.setNumberofUDPInterfaces(1);
            }

            // Row in the UDP header; the detector server sets row + 1 for the second interface.
            // Must follow setHostname() and setNumberofUDPInterfaces(), which reset it.
            for (int i = 0; i < mod_cfg.size(); i++)
                det.setRow(static_cast<int>(mod_cfg[i].module_id_in_data_stream * 2), {i});

            det.setTemperatureControl(true);
            det.setThresholdTemperature(experiment.GetDetectorSetup().GetTempThreshold_degC());

            auto tx_delay = experiment.GetDetectorSetup().GetTxDelay();
            for (int i = 0; i < tx_delay.size(); i++)
                det.setTransmissionDelayFrame(tx_delay[i], {i});

            if (experiment.GetUDPInterfaceCount() == 2)
                det.setReadoutSpeed(slsDetectorDefs::speedLevel::FULL_SPEED);
            else
                det.setReadoutSpeed(slsDetectorDefs::speedLevel::HALF_SPEED);

            det.setAutoComparatorDisable(true);
            if (!det.getPowerChip().squash(false)) {
                det.setPowerChip(true);
                std::this_thread::sleep_for(std::chrono::seconds(5));
            }

        } else {
            det.setInterruptSubframe(true);
            det.setTenGiga(true);

            auto trim_directory = experiment.GetDetectorSetup().GetTrimFileDirectory();
            if (!trim_directory.empty()) {
                std::vector<int> trim_en = experiment.GetDetectorSetup().GetTrimEnergies_eV();
                if (trim_en.empty())
                    throw JFJochException(JFJochExceptionCategory::Detector, "Trimming energies not provided");
                det.setTrimEnergies(trim_en);
                det.setSettingsPath(trim_directory);
            }
            auto trim_files = experiment.GetDetectorSetup().GetTrimFileNames();

            for (int i = 0; i < mod_cfg.size(); i++) {
                auto &cfg = mod_cfg[i];

                for (int h = 0; h < 2; h++) {
                    int logical = 2 * i + h;
                    int s = logical_to_sls[logical];
                    if (s < 0)
                        continue;

                    logger.Info("Configure network for half-module {} (SLS index {})", logical, s);

                    // The UDP destination port carries the LOGICAL module id and
                    // half, so the surviving modules land at the correct place in
                    // the assembled image regardless of the SLS index shift.
                    uint16_t port = 16384 + (cfg.data_stream << 8) + cfg.module_id_in_data_stream * 2 + h;
                    det.setDestinationUDPPort(port, s);
                    det.setDestinationUDPPort2(port, s);

                    det.setSourceUDPIP(sls::IpAddr(cfg.ipv4_src_addr_1), {s});
                    det.setDestinationUDPIP(sls::IpAddr(cfg.ipv4_dest_addr_1), {s});
                    det.setDestinationUDPMAC(sls::MacAddr(cfg.mac_addr_dest_1), {s});

                    if (!trim_files.empty())
                        det.loadTrimbits(trim_files[logical], {s});
                }
            }
        }
        det.setHighVoltage(experiment.GetDetectorSetup().GetHighVoltage());

        RefreshStatus(true);
    });
}

void SLSDetectorWrapper::Start(const DiffractionExperiment& experiment) {
    const uint64_t stop_count_at_call = stop_count;

    Slow("Start", SLOW_TIME_LIMIT, [&] {
        const auto m = GetModulesOrThrow();

        if (m->det_type == DetectorType::EIGER) {
            auto energy_threshold_ev = experiment.GetEigerThreshold_keV() * 1000.0f;
            if (det.getThresholdEnergy().squash(0) != energy_threshold_ev)
                det.setThresholdEnergy(energy_threshold_ev);

            // For EIGER exposure time needs to be updated for every measurement
            det.setDynamicRange(experiment.GetEigerBitDepth());
            det.setPeriod(experiment.GetDetectorPeriod());
            det.setExptime(experiment.GetFrameCountTime());
        }

        StopModules(*m);

        // Counted from one in every collection: GetCollectedImages reads how far the modules got
        det.setNextFrameNumber(1);
        frames_per_image = experiment.GetSummation();
        det.setNumberOfFrames(experiment.GetFrameNumPerTrigger() / experiment.GetStorageCellNumber());
        det.setNumberOfTriggers(experiment.GetNumTriggers());

        // Stop() always wins. One called since this Start() was called either is seen here, or reads the state of the
        // modules after the check that follows the start; it may have found them idle, or a module may have handled
        // its stop before the start, so the stop is sent from here.
        if (stop_count != stop_count_at_call)
            throw JFJochException(JFJochExceptionCategory::Detector, "Detector not started: stopped meanwhile");
        try {
            det.startDetector();
        } catch (...) {
            // Some modules may have started (e.g. the other ones were restarted and are not configured)
            try {
                StopModules(*m, true);
            } catch (...) {}
            throw;
        }
        if (stop_count != stop_count_at_call) {
            StopModules(*m, true); // whatever the modules say: the start may not show in their state yet
            throw JFJochException(JFJochExceptionCategory::Detector, "Detector not started: stopped meanwhile");
        }
    });
}

void SLSDetectorWrapper::Deactivate() {
    Slow("Deactivate", SLOW_TIME_LIMIT, [&] {
        const auto m = GetModulesOrThrow();
        StopModules(*m);
        if (m->det_type == DetectorType::JUNGFRAU) {
            det.setHighVoltage(0);
            std::this_thread::sleep_for(std::chrono::seconds(5));

            det.setPowerChip(false);
            det.setMaster(false, -1); // -1 = all modules, whichever one was master
            det.setSynchronization(false);
        }
        RefreshStatus(true);
    });
}

void SLSDetectorWrapper::Configure(const DiffractionExperiment &experiment) {
    Slow("Configure", SLOW_TIME_LIMIT, [&] {
        const auto m = GetModulesOrThrow();
        // Known in FAST_TIME_LIMIT, and not when the first setting runs into SLOW_TIME_LIMIT
        if (ReadState(*m, FastDeadline()) == DetectorState::NOT_CONNECTED)
            throw JFJochException(JFJochExceptionCategory::Detector, "Detector does not answer");
        if (m->det_type == DetectorType::JUNGFRAU) {
            if (experiment.IsFixedGainG1()) {
                det.setGainMode(slsDetectorDefs::gainMode::FIX_G1);
            } else {
                switch (experiment.GetDetectorMode()) {
                    case DetectorMode::PedestalG1:
                        det.setGainMode(slsDetectorDefs::gainMode::FORCE_SWITCH_G1);
                        break;
                    case DetectorMode::PedestalG2:
                        det.setGainMode(slsDetectorDefs::gainMode::FORCE_SWITCH_G2);
                        break;
                    default:
                        det.setGainMode(slsDetectorDefs::gainMode::DYNAMIC);
                        break;
                }
            }

            det.setStorageCellStart(experiment.GetStorageCellStart());
            det.setNumberOfAdditionalStorageCells(experiment.GetStorageCellNumber() - 1);
            det.setStorageCellDelay(experiment.GetStorageCellDelay() - MIN_STORAGE_CELL_DELAY);

            if (experiment.IsUsingGainHG0())
                det.setSettings(slsDetectorDefs::HIGHGAIN0);
            else
                det.setSettings(slsDetectorDefs::GAIN0);

            if (experiment.IsDetectorModuleSync()) {
                det.setMaster(true, static_cast<int>(experiment.GetDetectorSetup().GetMasterModule()));
                det.setSynchronization(true);
            }
            det.setDelayAfterTrigger(experiment.GetDetectorDelay());
        } else {
            auto energy_threshold = experiment.GetDetectorSettings().GetEigerThreshold_keV();
            if (energy_threshold.has_value())
                det.setThresholdEnergy(std::lround(energy_threshold.value() * 1000.0));
        }

        // Burst and gated are EIGER only, a JUNGFRAU server refuses them
        switch (experiment.GetDetectorTiming()) {
            case DetectorTiming::Auto:
                det.setTimingMode(slsDetectorDefs::timingMode::AUTO_TIMING);
                break;
            case DetectorTiming::Trigger:
                det.setTimingMode(slsDetectorDefs::timingMode::TRIGGER_EXPOSURE);
                break;
            case DetectorTiming::Burst:
                det.setTimingMode(slsDetectorDefs::timingMode::BURST_TRIGGER);
                break;
            case DetectorTiming::Gated:
                det.setTimingMode(slsDetectorDefs::timingMode::GATED);
                break;
        }

        det.setPeriod(experiment.GetDetectorPeriod());
        det.setExptime(experiment.GetFrameCountTime());

        RefreshStatus(true);
    });
}

void SLSDetectorWrapper::LoadPixelMask(PixelMask &mask) {
    // Do nothing
}
