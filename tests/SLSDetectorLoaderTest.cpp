// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <chrono>
#include <cstdlib>
#include <sys/mman.h>
#include <catch2/catch_all.hpp>

#include "../common/DiffractionExperiment.h"
#include "../common/JFJochException.h"
#include "../detector_control/SLSDetectorLoader.h"

// No detector is needed: all versions load into one process, stay apart, and their exceptions are ours
TEST_CASE("SLSDetectorLoader_AllVersions", "[SLSDetectorLoader]") {
    setenv("SLSDETNAME", "jfjoch_test", 1);   // not the shared memory of a broker running on this machine
    for (const int64_t version : {8, 9, 8}) {
        auto detector = MakeSLSDetector(version);
        CHECK_THROWS_AS(detector->Trigger(), JFJochException);
    }
    CHECK_THROWS_AS(MakeSLSDetector(7), JFJochException);
    shm_unlink("/slsDetectorPackage_detector_0_jfjoch_test");
}

// No detector is needed either to see that its absence holds nobody up: nothing listens on port 1
TEST_CASE("SLSDetectorWrapper_NoDetector", "[SLSDetectorLoader]") {
    setenv("SLSDETNAME", "jfjoch_test", 1);
    auto detector = MakeSLSDetector(8);

    CHECK(detector->GetState() == DetectorState::NOT_CONNECTED);
    CHECK(detector->GetStatus().detector_state == DetectorState::NOT_CONNECTED);
    CHECK_NOTHROW(detector->Stop());
    CHECK_FALSE(detector->GetCollectedImages().has_value());

    DiffractionExperiment experiment(DetJF(2, 2, 8, 36, true, "no detector", {"127.0.0.1:1", "127.0.0.1:3"}));
    const auto start = std::chrono::steady_clock::now();
    CHECK_THROWS_AS(detector->Initialize(experiment, {{"00:00:00:00:00:00", "10.1.50.1", 1234}}), JFJochException);
    CHECK_THROWS_AS(detector->Configure(experiment), JFJochException);
    CHECK_THROWS_AS(detector->Start(experiment), JFJochException);
    CHECK_THROWS_AS(detector->Deactivate(), JFJochException);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));

    CHECK(detector->GetState() == DetectorState::NOT_CONNECTED);
    CHECK_NOTHROW(detector->Stop());
    shm_unlink("/slsDetectorPackage_detector_0_jfjoch_test");
}
