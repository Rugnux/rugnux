// SPDX-FileCopyrightText: 2025 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <catch2/catch_all.hpp>

#include "../common/DiffractionExperiment.h"
#include "../writer/FileWriter.h"
#include "../xds-plugin/plugin.h"

namespace {
    void CleanupFiles(const std::string& prefix, int file_count) {
        remove((prefix + "_master.h5").c_str());
        for (int i = 1; i <= file_count; ++i) {
            char data_file[256];
            snprintf(data_file, sizeof(data_file), "%s_data_%06d.h5", prefix.c_str(), i);
            remove(data_file);
        }
    }

    void ClosePlugin() {
        int error_flag = 0;
        plugin_close(&error_flag);
        REQUIRE(error_flag == 0);
    }
}

TEST_CASE("XDSPlugin_GetData_VDS", "[HDF5][XDS][Plugin]") {
    DiffractionExperiment x(DetJF(1));

    x.FilePrefix("test_xds_vds").ImagesPerTrigger(3).ImagesPerFile(1).OverwriteExistingFiles(true);
    x.SetFileWriterFormat(FileWriterFormat::NXmxVDS);
    x.BitDepthImage(16).PixelSigned(false);
    x.BeamX_pxl(100).BeamY_pxl(200).DetectorDistance_mm(150)
        .IncidentEnergy_keV(WVL_1A_IN_KEV)
        .FrameTime(std::chrono::microseconds(500), std::chrono::microseconds(10));
    x.Compression(CompressionAlgorithm::NO_COMPRESSION);

    RegisterHDF5Filter();

    std::vector<uint32_t> pixel_mask(x.GetPixelsNum(), 0);
    std::vector<uint16_t> image(x.GetPixelsNum(), 7);
    image[0] = UINT16_MAX;
    image[1] = 123;

    {
        StartMessage start_message;
        x.FillMessage(start_message);
        start_message.pixel_mask["default"] = pixel_mask;

        FileWriter file_set(start_message);

        for (int i = 0; i < 3; ++i) {
            DataMessage message{};
            image[5678] = static_cast<uint16_t>(200 + i);
            message.image = CompressedImage(image, x.GetXPixelsNum(), x.GetYPixelsNum());
            message.number = i;
            REQUIRE_NOTHROW(file_set.WriteHDF5(message));
        }

        EndMessage end_message;
        end_message.max_image_number = 3;
        file_set.WriteHDF5(end_message);
        file_set.Finalize();
    }

    {
        int info[1024] = {};
        int error_flag = 0;

        REQUIRE_NOTHROW(plugin_open("test_xds_vds_master.h5", info, &error_flag));
        REQUIRE(error_flag == 0);

        int nx = 0, ny = 0, nbytes = 0, number_of_frames = 0;
        float qx = 0.0f, qy = 0.0f;

        REQUIRE_NOTHROW(plugin_get_header(&nx, &ny, &nbytes, &qx, &qy, &number_of_frames, info, &error_flag));
        REQUIRE(error_flag == 0);

        CHECK(nx == static_cast<int>(x.GetXPixelsNum()));
        CHECK(ny == static_cast<int>(x.GetYPixelsNum()));
        CHECK(nbytes == 2);
        CHECK(number_of_frames == 3);

        std::vector<int> data(static_cast<size_t>(nx) * static_cast<size_t>(ny), 0);

        int frame_number = 2;
        REQUIRE_NOTHROW(plugin_get_data(&frame_number, &nx, &ny, data.data(), info, &error_flag));
        REQUIRE(error_flag == 0);

        CHECK(data[0] == -1);
        CHECK(data[1] == 123);
        CHECK(data[5678] == 201);

        ClosePlugin();
    }

    CleanupFiles("test_xds_vds", 3);
    REQUIRE(H5Fget_obj_count(H5F_OBJ_ALL, H5F_OBJ_ALL) == 0);
}

TEST_CASE("XDSPlugin_GetData_Legacy", "[HDF5][XDS][Plugin]") {
    DiffractionExperiment x(DetJF(1));

    x.FilePrefix("test_xds_legacy").ImagesPerTrigger(2).ImagesPerFile(1).OverwriteExistingFiles(true);
    x.SetFileWriterFormat(FileWriterFormat::NXmxLegacy);
    x.BitDepthImage(16).PixelSigned(true);
    x.BeamX_pxl(100).BeamY_pxl(200).DetectorDistance_mm(150)
        .IncidentEnergy_keV(WVL_1A_IN_KEV)
        .FrameTime(std::chrono::microseconds(500), std::chrono::microseconds(10));
    x.Compression(CompressionAlgorithm::NO_COMPRESSION);

    RegisterHDF5Filter();

    std::vector<uint32_t> pixel_mask(x.GetPixelsNum(), 0);
    pixel_mask[3] = 1u << 30; // module edge
    pixel_mask[4] = 1u << 31; // chip edge
    std::vector<int16_t> image(x.GetPixelsNum(), 0);
    image[0] = INT16_MAX; // saturated
    image[1] = INT16_MIN; // error marker
    image[2] = 456;
    image[3] = 50;
    image[4] = 60;

    {
        StartMessage start_message;
        x.FillMessage(start_message);
        start_message.pixel_mask["default"] = pixel_mask;

        FileWriter file_set(start_message);

        for (int i = 0; i < 2; ++i) {
            DataMessage message{};
            image[5678] = static_cast<int16_t>(10 + i);
            message.image = CompressedImage(image, x.GetXPixelsNum(), x.GetYPixelsNum());
            message.number = i;
            REQUIRE_NOTHROW(file_set.WriteHDF5(message));
        }

        EndMessage end_message;
        end_message.max_image_number = 2;
        file_set.WriteHDF5(end_message);
        file_set.Finalize();
    }

    {
        int info[1024] = {};
        int error_flag = 0;

        REQUIRE_NOTHROW(plugin_open("test_xds_legacy_master.h5", info, &error_flag));
        REQUIRE(error_flag == 0);

        int nx = 0, ny = 0, nbytes = 0, number_of_frames = 0;
        float qx = 0.0f, qy = 0.0f;

        REQUIRE_NOTHROW(plugin_get_header(&nx, &ny, &nbytes, &qx, &qy, &number_of_frames, info, &error_flag));
        REQUIRE(error_flag == 0);
        REQUIRE(number_of_frames == 2);

        std::vector<int> data(static_cast<size_t>(nx) * static_cast<size_t>(ny), 0);

        int frame_number = 1;
        REQUIRE_NOTHROW(plugin_get_data(&frame_number, &nx, &ny, data.data(), info, &error_flag));
        REQUIRE(error_flag == 0);

        // A saturated pixel of a signed image is passed through, so XDS sees it above OVERLOAD
        CHECK(data[0] == INT16_MAX);
        CHECK(data[1] == -1);
        CHECK(data[2] == 456);
        CHECK(data[3] == -2);
        CHECK(data[4] == -2);
        CHECK(data[5678] == 10);

        frame_number = 2;
        REQUIRE_NOTHROW(plugin_get_data(&frame_number, &nx, &ny, data.data(), info, &error_flag));
        REQUIRE(error_flag == 0);
        CHECK(data[5678] == 11);

        ClosePlugin();
    }

    CleanupFiles("test_xds_legacy", 2);
    REQUIRE(H5Fget_obj_count(H5F_OBJ_ALL, H5F_OBJ_ALL) == 0);
}

TEST_CASE("XDSPlugin_GetData_Integrated", "[HDF5][XDS][Plugin]") {
    DiffractionExperiment x(DetJF(1));

    x.FilePrefix("test_xds_integrated").ImagesPerTrigger(3).OverwriteExistingFiles(true);
    x.SetFileWriterFormat(FileWriterFormat::NXmxIntegrated);
    x.BitDepthImage(16).PixelSigned(false);
    x.BeamX_pxl(100).BeamY_pxl(200).DetectorDistance_mm(150)
        .IncidentEnergy_keV(WVL_1A_IN_KEV)
        .FrameTime(std::chrono::microseconds(500), std::chrono::microseconds(10));
    x.Compression(CompressionAlgorithm::NO_COMPRESSION);

    RegisterHDF5Filter();

    AzimuthalIntegrationSettings azint_settings;
    azint_settings.AzimuthalBinCount(4);
    x.ImportAzimuthalIntegrationSettings(azint_settings);
    // Unset high q = "as far as the detector reaches"; the experiment resolves it against the geometry.
    azint_settings = x.GetAzimuthalIntegrationSettings();

    std::vector<uint16_t> image(x.GetPixelsNum(), 0);
    image[0] = UINT16_MAX;
    image[1] = 321;
    image[5678] = 777;

    {
        StartMessage start_message;
        x.FillMessage(start_message);
        start_message.pixel_mask["default"] = std::vector<uint32_t>(x.GetPixelsNum(), 0);

        FileWriter file_set(start_message);

        for (int i = 0; i < 3; ++i) {
            DataMessage message{};
            image[5678] = static_cast<uint16_t>(777 + i);
            message.image = CompressedImage(image, x.GetXPixelsNum(), x.GetYPixelsNum());
            message.number = i;
            message.az_int_profile = std::vector<float>(azint_settings.GetBinCount(), static_cast<float>(10 + i));
            REQUIRE_NOTHROW(file_set.WriteHDF5(message));
        }

        EndMessage end_message;
        end_message.max_image_number = 3;
        file_set.WriteHDF5(end_message);
        file_set.Finalize();
    }

    {
        int info[1024] = {};
        int error_flag = 0;

        REQUIRE_NOTHROW(plugin_open("test_xds_integrated_master.h5", info, &error_flag));
        REQUIRE(error_flag == 0);

        int nx = 0, ny = 0, nbytes = 0, number_of_frames = 0;
        float qx = 0.0f, qy = 0.0f;

        REQUIRE_NOTHROW(plugin_get_header(&nx, &ny, &nbytes, &qx, &qy, &number_of_frames, info, &error_flag));
        REQUIRE(error_flag == 0);

        CHECK(nx == static_cast<int>(x.GetXPixelsNum()));
        CHECK(ny == static_cast<int>(x.GetYPixelsNum()));
        CHECK(qx == Catch::Approx(0.075));
        CHECK(qy == Catch::Approx(0.075));
        CHECK(nbytes == 2);
        CHECK(number_of_frames == 3);

        std::vector<int> data(static_cast<size_t>(nx) * static_cast<size_t>(ny), 0);

        int frame_number = 3;
        REQUIRE_NOTHROW(plugin_get_data(&frame_number, &nx, &ny, data.data(), info, &error_flag));
        REQUIRE(error_flag == 0);

        CHECK(data[0] == -1);
        CHECK(data[1] == 321);
        CHECK(data[5678] == 779);

        ClosePlugin();
    }

    remove("test_xds_integrated_master.h5");
    REQUIRE(H5Fget_obj_count(H5F_OBJ_ALL, H5F_OBJ_ALL) == 0);
}

TEST_CASE("XDSPlugin_MalformedDataFiles", "[HDF5][XDS][Plugin]") {
    RegisterHDF5Filter();
    const std::string name = "test_xds_malformed_master.h5";
    const auto write = [&](const std::vector<hsize_t> &first_dim) {
        HDF5File file(name);
        HDF5Group entry(file, "entry");
        HDF5Group instrument(entry, "instrument");
        HDF5Group detector(instrument, "detector");
        detector.SaveScalar("x_pixel_size", 75e-6);
        detector.SaveScalar("y_pixel_size", 75e-6);
        detector.SaveVector("pixel_mask", std::vector<uint32_t>(6 * 8, 0), {6, 8});
        HDF5Group data(entry, "data");
        if (first_dim[0] > 0)
            data.SaveVector("data_000001", std::vector<uint16_t>(first_dim[0] * 6 * 8, 3), first_dim);
        else {
            const hid_t space = H5Screate_simple(3, first_dim.data(), nullptr);
            H5Dclose(H5Dcreate2(data.GetID(), "data_000001", H5T_NATIVE_UINT16, space, H5P_DEFAULT, H5P_DEFAULT,
                                H5P_DEFAULT));
            H5Sclose(space);
        }
        data.SaveVector("data_000002", std::vector<uint32_t>(2 * 6 * 8, 4), {2, 6, 8});
    };
    int info[1024] = {}, error_flag = 0, nx = 0, ny = 0, nbytes = 0, number_of_frames = 0;
    float qx = 0, qy = 0;

    // No images in the first data file: how many a file holds is not known
    write({0, 6, 8});
    plugin_open(name.c_str(), info, &error_flag);
    if (error_flag == 0)
        plugin_get_header(&nx, &ny, &nbytes, &qx, &qy, &number_of_frames, info, &error_flag);
    if (error_flag == 0) {
        int frame = 1;
        std::vector<int> pixels(6 * 8);
        plugin_get_data(&frame, &nx, &ny, pixels.data(), info, &error_flag);
    }
    CHECK(error_flag < 0);
    plugin_close(&error_flag);

    // 16-bit pixels in the first data file, 32-bit ones in the second
    write({2, 6, 8});
    plugin_open(name.c_str(), info, &error_flag);
    REQUIRE(error_flag == 0);
    plugin_get_header(&nx, &ny, &nbytes, &qx, &qy, &number_of_frames, info, &error_flag);
    REQUIRE(error_flag == 0);
    std::vector<int> pixels(static_cast<size_t>(nx) * ny);
    int frame = 1;
    plugin_get_data(&frame, &nx, &ny, pixels.data(), info, &error_flag);
    CHECK(error_flag == 0);
    CHECK(pixels[0] == 3);
    frame = 3;
    plugin_get_data(&frame, &nx, &ny, pixels.data(), info, &error_flag);
    CHECK(error_flag < 0);
    ClosePlugin();
    remove(name.c_str());
}

// An image without a chunk was never written: HDF5 would give its fill value, zeros that XDS takes for measured
TEST_CASE("XDSPlugin_DeflatedImageNeverWritten", "[HDF5][XDS][Plugin]") {
    const std::string name = "test_xds_never_written.h5";
    const hsize_t dims[3] = {3, 6, 8}, one[3] = {1, 6, 8};
    {
        HDF5File file(name);
        HDF5Group entry(file, "entry");
        HDF5Group instrument(entry, "instrument");
        HDF5Group detector(instrument, "detector");
        detector.SaveScalar("x_pixel_size", 75e-6);
        detector.SaveScalar("y_pixel_size", 75e-6);
        detector.SaveVector("pixel_mask", std::vector<uint32_t>(6 * 8, 0), {6, 8});
        HDF5Group data(entry, "data");
        const hid_t space = H5Screate_simple(3, dims, nullptr), image_space = H5Screate_simple(3, one, nullptr);
        const hid_t dcpl = H5Pcreate(H5P_DATASET_CREATE);
        H5Pset_chunk(dcpl, 3, one);
        H5Pset_deflate(dcpl, 4);
        const hid_t dset = H5Dcreate2(data.GetID(), "data", H5T_STD_U16LE, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
        const std::vector<uint16_t> image(6 * 8, 7);
        for (const hsize_t i: {0, 2}) {
            const hsize_t start[3] = {i, 0, 0};
            H5Sselect_hyperslab(space, H5S_SELECT_SET, start, nullptr, one, nullptr);
            REQUIRE(H5Dwrite(dset, H5T_NATIVE_UINT16, image_space, space, H5P_DEFAULT, image.data()) >= 0);
        }
        H5Dclose(dset);
        H5Pclose(dcpl);
        H5Sclose(image_space);
        H5Sclose(space);
    }
    int info[1024] = {}, error_flag = 0, nx = 0, ny = 0, nbytes = 0, number_of_frames = 0;
    float qx = 0, qy = 0;
    plugin_open(name.c_str(), info, &error_flag);
    REQUIRE(error_flag == 0);
    plugin_get_header(&nx, &ny, &nbytes, &qx, &qy, &number_of_frames, info, &error_flag);
    REQUIRE(error_flag == 0);
    REQUIRE(number_of_frames == 3);
    std::vector<int> pixels(static_cast<size_t>(nx) * ny);
    for (int frame = 1; frame <= 3; frame++) {
        INFO("frame " << frame);
        plugin_get_data(&frame, &nx, &ny, pixels.data(), info, &error_flag);
        CHECK(error_flag == (frame == 2 ? -1 : 0));
        if (frame != 2)
            CHECK(pixels[0] == 7);
    }
    ClosePlugin();
    remove(name.c_str());
}
