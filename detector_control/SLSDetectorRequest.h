// SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <chrono>
#include <cstddef>
#include <vector>
#include <netinet/in.h>

// Requests to a detector server of the slsDetectorPackage that cannot block: the client of the package
// (sls::Detector) has no timeout, so one module that is switched off or hangs would hold the caller for ever.
//
// A detector server takes one request per TCP connection: the number of the function (sls_detector_funcs.h) and
// its arguments; it answers with OK or FAIL, followed by the return value or by a message of MAX_STR_LENGTH bytes.
// This, and the arguments of the few functions SLSDetectorWrapper asks for here, is all that is taken from the
// inside of the package.

using SLSDeadline = std::chrono::steady_clock::time_point;

// One request. Connecting, sending and receiving all end at `deadline`; throws std::runtime_error if the server
// did not answer by then, refused the connection or answered FAIL.
void SLSRequest(const sockaddr_in &server, int function, const void *args, size_t args_size,
                void *retval, size_t retval_size, SLSDeadline deadline);

template <class Ret>
Ret SLSRequest(const sockaddr_in &server, int function, SLSDeadline deadline) {
    Ret retval{};
    SLSRequest(server, function, nullptr, 0, &retval, sizeof(retval), deadline);
    return retval;
}

template <class Ret, class Arg>
Ret SLSRequest(const sockaddr_in &server, int function, const Arg &arg, SLSDeadline deadline) {
    Ret retval{};
    SLSRequest(server, function, &arg, sizeof(arg), &retval, sizeof(retval), deadline);
    return retval;
}

// The last resort for a call that blocks inside sls::Detector: shuts down the TCP connections of this process to
// `servers`, connected or still connecting, except those of SLSRequest. The blocked call then throws.
void SLSShutdownOtherConnections(const std::vector<sockaddr_in> &servers);
