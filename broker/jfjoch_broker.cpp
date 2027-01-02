// SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only
// Using OpenAPI licensed with Apache License 2.0

#include <csignal>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "../common/CUDAWrapper.h"
#include "../common/GitInfo.h"
#include "../common/Logger.h"
#include "../common/print_license.h"
#include "../detector_control/DectrisSimplonClient.h"
#include "../image_analysis/indexing/IndexerThreadPool.h"
#include "../writer/HDF5Objects.h"

#include "JFJochBrokerHttp.h"
#include "JFJochBrokerParser.h"

int main(int argc, char **argv) {
    // The signals that end the broker are not handled: they are blocked in every thread (all are made
    // after this), and main takes them with sigwait() when everything runs
    sigset_t end_signals;
    sigemptyset(&end_signals);
    for (int sig: {SIGQUIT, SIGINT, SIGTERM, SIGHUP})
        sigaddset(&end_signals, sig);
    pthread_sigmask(SIG_BLOCK, &end_signals, nullptr);

    RegisterHDF5Filter();
    print_license("jfjoch_broker");

    if ((argc == 1) || (argc > 3)) {
        std::cout << "Usage ./jfjoch_broker <JSON config> {[<address>:]<TCP http port>}" << std::endl;
        return EXIT_FAILURE;
    }

    HttpListenAddress http;
    if (argc >= 3) http = ParseHttpListenAddress(argv[2]);

    Logger logger("jfjoch_broker");
    logger.Info("jfjoch_broker {} (git {}), built with {}", jfjoch_version(), jfjoch_git_sha1().substr(0, 6),
                jfjoch_build_info(true));
    create_gpu_contexts(0);   // ahead of the first collection
    // Indexers kept for the life of the broker; never destroyed, the CUDA runtime may be gone at exit
    [[maybe_unused]] static const FFTIndexerReuse *fft_indexers = new FFTIndexerReuse;

    org::openapitools::server::model::Jfjoch_settings settings;
    std::ifstream file(argv[1]);
    try {
        nlohmann::json input = nlohmann::json::parse(file);
        settings = input;
        settings.validate();
        logger.Info("JSON configuration file read properly");
    } catch (const std::exception &e) {
        logger.Error("Error reading JSON configuration file: " + std::string(e.what()));
        return EXIT_FAILURE;
    }

    if (settings.numaPolicyIsSet())
        logger.Warning("NUMA policy is deprecated and ignored - processed are split over all the CPUs/GPUs in the system");
    const bool verbose = settings.verboseIsSet() && settings.isVerbose();
    logger.Verbose(verbose);
    Logger::ServiceLevel("JFJochBroker", verbose ? spdlog::level::debug : spdlog::level::info);
    // What rugnux logs as it processes is its result, and that reaches the user through the live status,
    // the end message and the written files: the journal keeps its errors only, and all of it when verbose.
    for (const auto &service: {"Rugnux", "ScaleOnTheFly"})
        Logger::ServiceLevel(service, verbose ? spdlog::level::debug : spdlog::level::err);

    std::unique_ptr<ImagePusher> image_pusher = ParseImagePusher(settings);
    if (image_pusher)
        logger.Info(image_pusher->PrintSetup());

    std::vector<DetectorSetup> det_setup;
    for (const auto &d: settings.getDetector())
        det_setup.push_back(ParseDetectorSetup(d));

    if (det_setup.empty()) {
        logger.Error("At least one detector need to be defined in the config file");
        return EXIT_FAILURE;
    }

    DiffractionExperiment experiment(det_setup[0]);
    ParseFacilityConfiguration(settings, experiment);

    SpotFindingSettings spot_finding_settings = ParseSpotFindingSettings(settings);

    AcquisitionDeviceGroup aq_devices;
    ParseAcquisitionDeviceGroup(settings, aq_devices);
    experiment.DataStreams(aq_devices.size());

    int32_t send_buffer_size_MiB = settings.getImageBufferMiB();
    std::unique_ptr<JFJochReceiverService> receiver =
        std::make_unique<JFJochReceiverService>(aq_devices, logger, *image_pusher, send_buffer_size_MiB);
    ParseReceiverSettings(settings, *receiver);

    JFJochBrokerHttp broker(experiment, spot_finding_settings);
    broker.FrontendDirectory(settings.getFrontendDirectory());

    for (const auto &d: det_setup)
        broker.AddDetectorSetup(d);

    if (receiver)
        broker.Services().Receiver(receiver.get());
    ParseRugnuxSettings(settings, broker.Services());

    httplib::Server server;
    // Set here rather than through httplib's compile-time default.
    server.new_task_queue = [] { return new httplib::ThreadPool(16, 64); };
    // A connection keeps its thread between requests, as before cpp-httplib 0.73.0
    server.set_keep_alive_parking(false);
    // One broker per port. httplib's own default is SO_REUSEPORT, and with it a second broker started on
    // the port of a running one is given half of the connections, a cancel meant for the other among them.
    server.set_socket_options([](socket_t sock) {
        httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
    });

    server.Get("/", [](const httplib::Request &req, httplib::Response &res) {
        res.status = 302; // Found (temporary redirect)
        res.set_header("Location", "/frontend");
    });
    server.set_mount_point("/frontend", settings.getFrontendDirectory());

    signal(SIGPIPE, SIG_IGN);

    broker.attach(server);

    logger.Info("Starting HTTP server on {}:{}", http.address, http.port);
    if (!server.bind_to_port(http.address, http.port)) {
        logger.Error("Failed to start HTTP server on {}:{}", http.address, http.port);
        return EXIT_FAILURE;
    }
    std::thread http_thread([&] { server.listen_after_bind(); });

    int sig;
    sigwait(&end_signals, &sig);
    logger.Info("Signal {}: ending", sig);
    // No new request is taken, and a collection that is running is cancelled: the detector is stopped
    // and the files are closed as after /cancel. The detector stays on. The broker is destroyed, on
    // return, when the collection has ended.
    server.stop();
    broker.Cancel();
    http_thread.join();
    return EXIT_SUCCESS;
}
