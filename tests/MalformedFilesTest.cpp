// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

// Files that state what they do not hold - sizes, counts, positions, shapes - have to end in an error (or be
// read without the part that makes no sense), not in a crash, a hang or an allocation of what they state.

#include <catch2/catch_all.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <hdf5.h>
#include <string>
#include <vector>

#include <gemmi/mtz.hpp>

#include "../common/DetectorGeometryFixed.h"
#include "../common/JFJochException.h"
#include "../compression/JFJochGzip.h"
#include "../image_analysis/LoadFCalcFromMtz.h"
#include "../preview/JFJochTIFF.h"
#include "../reader/CrystFELGeometry.h"
#include "../reader/JFJochCBFReader.h"
#include "../reader/JFJochHDF5Reader.h"
#include "../reader/JFJochSFRMReader.h"
#include "../reader/JFJochSMVReader.h"
#include "../reader/JFJochXFELReader.h"
#include "../reader/MiniCBF.h"
#include "../reader/SFRM.h"
#include "../reader/SMV.h"
#include "../reader/SweepLayout.h"
#include "../writer/HDF5Objects.h"
#include "../writer/RugnuxModelFile.h"
#include "../writer/RugnuxReflectionFile.h"

namespace {

void WriteText(const std::string &name, const std::string &text) {
    std::ofstream(name, std::ios::binary) << text;
}

void Replace(const std::string &file, const std::string &path) {
    const hid_t f = H5Fopen(file.c_str(), H5F_ACC_RDWR, H5P_DEFAULT);
    REQUIRE(H5Ldelete(f, path.c_str(), H5P_DEFAULT) >= 0);
    H5Fclose(f);
}

// A chunked dataset that states dims and holds nothing
void WriteEmptyDataset(hid_t loc, const std::string &name, hid_t type, const std::vector<hsize_t> &dims) {
    const std::vector<hsize_t> chunk(dims.size(), 1);
    const hid_t space = H5Screate_simple(static_cast<int>(dims.size()), dims.data(), nullptr);
    const hid_t dcpl = H5Pcreate(H5P_DATASET_CREATE);
    H5Pset_chunk(dcpl, static_cast<int>(chunk.size()), chunk.data());
    const hid_t ds = H5Dcreate2(loc, name.c_str(), type, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
    REQUIRE(ds >= 0);
    H5Dclose(ds);
    H5Pclose(dcpl);
    H5Sclose(space);
}

constexpr hsize_t NX = 8, NY = 6, NIMAGES = 2;

// The least an NXmx file has to state, with its images in it; more adds to it.
template <class More>
void WriteMaster(const std::string &name, More more, bool images = true) {
    HDF5File master(name);
    HDF5Group entry(master, "entry");
    HDF5Group instrument(entry, "instrument");
    HDF5Group beam(instrument, "beam");
    beam.SaveScalar("incident_wavelength", 1.0);
    HDF5Group detector(instrument, "detector");
    detector.SaveScalar("description", "Synthetic");
    detector.SaveScalar("beam_center_x", 4.0);
    detector.SaveScalar("beam_center_y", 3.0);
    detector.SaveScalar("distance", 0.1);
    detector.SaveScalar("x_pixel_size", 75e-6);
    HDF5Group data(entry, "data");
    if (images)
        data.SaveVector("data", std::vector<uint16_t>(NIMAGES * NY * NX, 5), {NIMAGES, NY, NX});
    more(master);
}

// A master that has to be read, with both of its images
void CheckReads(const std::string &name) {
    JFJochHDF5Reader reader;
    REQUIRE_NOTHROW(reader.ReadFile(name));
    CHECK(reader.GetNumberOfImages() == NIMAGES);
    REQUIRE_NOTHROW(reader.LoadImage(1));
}

}  // namespace

TEST_CASE("MalformedFiles_SMV", "[portable]") {
    const auto header = [](const std::string &bytes, const std::string &n1, const std::string &n2) {
        std::string h = "{\nHEADER_BYTES=" + bytes + ";\nDIM=2;\nBYTE_ORDER=little_endian;\nTYPE=unsigned_short;\nSIZE1="
                        + n1 + ";\nSIZE2=" + n2 + ";\nPIXEL_SIZE=0.1;\nDISTANCE=100;\nWAVELENGTH=1.0;\n"
                          "OSC_START=0;\nOSC_RANGE=1;\nBEAM_CENTER_X=0.2;\nBEAM_CENTER_Y=0.2;\n}\n";
        h.resize(512, ' ');
        return h + std::string(2 * 4 * 4, '\1');
    };
    WriteText("malformed_001.img", header("512", "4", "4"));
    CHECK(smv::ReadHeader("malformed_001.img").nx == 4);
    for (const auto &h: {header("-1024", "4", "4"), header("512", "nan", "4"), header("512", "1e30", "4"),
                         header("512", "2147483647", "2147483647"), header("512", "4", "-4")}) {
        WriteText("malformed_001.img", h);
        JFJochSMVReader reader;
        CHECK_THROWS_AS(reader.ReadFiles("malformed_001.img"), JFJochException);
    }
    remove("malformed_001.img");
}

TEST_CASE("MalformedFiles_TIFF", "[TIFF][portable]") {
    SuppressTIFFErrors();
    const std::vector<uint32_t> values(4096 * 2, 7);
    const std::string good = WriteTIFFToString(CompressedImage(values, 4096, 2));
    // good with the value of one tag of its directory replaced
    const auto with_tag = [&](uint16_t tag, uint32_t value) {
        std::string s = good;
        uint32_t directory;
        std::memcpy(&directory, s.data() + 4, 4);
        uint16_t entries;
        std::memcpy(&entries, s.data() + directory, 2);
        for (size_t e = directory + 2; e < directory + 2 + entries * 12u; e += 12) {
            if (std::memcmp(s.data() + e, &tag, 2) != 0)
                continue;
            const uint16_t type_long = 4;
            std::memcpy(s.data() + e + 2, &type_long, 2);
            std::memcpy(s.data() + e + 8, &value, 4);
        }
        return s;
    };
    std::vector<uint8_t> buffer;
    CHECK_NOTHROW(ReadTIFF(with_tag(257, 2), buffer));
    CHECK_THROWS_AS(ReadTIFF(with_tag(257, 4000000000u), buffer), JFJochException);   // lines
    CHECK_THROWS_AS(ReadTIFF(with_tag(256, 4000000000u), buffer), JFJochException);   // columns
    buffer = {};
    CHECK_THROWS_AS(ReadTIFF(with_tag(257, 60000), buffer), JFJochException);
    CHECK(buffer.size() < 1024 * 1024);   // no memory is filled for lines that are not in the file
}

TEST_CASE("MalformedFiles_SFRM", "[portable]") {
    const auto header = [](const std::string &blocks, const std::string &rows) {
        std::string h;
        for (const auto &[key, value]: std::vector<std::pair<std::string, std::string>>{
                {"FORMAT", "100"}, {"VERSION", "11"}, {"HDRBLKS", blocks}, {"NOVERFL", "-1 0 0"}, {"NPIXELB", "1 1"},
                {"NROWS", rows}, {"NCOLS", "8"}, {"WORDORD", "0"}, {"LONGORD", "0"}}) {
            std::string line = key;
            line.resize(7, ' ');
            line += ":" + value;
            line.resize(80, ' ');
            h += line;
        }
        h.resize(15 * 512, ' ');
        return h + std::string(64, '\1');
    };
    for (const auto &h: {header("2000000000", "8"), header("15", "1e55"), header("15", "2000000000")}) {
        WriteText("malformed_01_0001.sfrm", h);
        JFJochSFRMReader reader;
        CHECK_THROWS_AS(reader.ReadFiles("malformed_01_0001.sfrm"), JFJochException);
    }
    remove("malformed_01_0001.sfrm");
}

TEST_CASE("MalformedFiles_CBF", "[portable]") {
    const auto file = [](const std::string &comment, const std::string &nx, const std::string &ny,
                         const std::string &nelem) {
        std::string f = "###CBF: VERSION 1.5\n\ndata_x\n\n_array_data.header_convention \"SLS_1.0\"\n"
                        "_array_data.header_contents\n;\n" + comment + "\n# Pixel_size 172e-6 m x 172e-6 m\n"
                        "# Wavelength 1.0 A\n# Detector_distance 0.1 m\n# Beam_xy (2.00, 2.00) pixels\n"
                        "# Start_angle 0.0 deg.\n# Angle_increment 1.0 deg.\n;\n\n_array_data.data\n;\n"
                        "--CIF-BINARY-FORMAT-SECTION--\nContent-Type: application/octet-stream;\n"
                        "     conversions=\"x-CBF_BYTE_OFFSET\"\nContent-Transfer-Encoding: BINARY\n"
                        "X-Binary-Size: 16\nX-Binary-ID: 1\nX-Binary-Element-Type: \"signed 32-bit integer\"\n"
                        "X-Binary-Element-Byte-Order: LITTLE_ENDIAN\nX-Binary-Number-of-Elements: " + nelem + "\n"
                        "X-Binary-Size-Fastest-Dimension: " + nx + "\nX-Binary-Size-Second-Dimension: " + ny + "\n"
                        "X-Binary-Size-Padding: 0\n\n";
        return f + "\x0c\x1a\x04\xd5" + std::string(16, '\1') + "\n--CIF-BINARY-FORMAT-SECTION----\n;\n";
    };
    // std::regex ran out of stack on a header this long
    const std::string plain = file("# Detector: PILATUS", "4", "4", "16");
    const std::string longer = file("# " + std::string(120000, 'x') + "\n" + std::string(120000, '\n'),
                                    "4", "4", "16");
    for (const auto &f: {plain, longer}) {
        WriteText("malformed_00001.cbf", f);
        const auto h = minicbf::ReadHeader("malformed_00001.cbf");
        CHECK(h.nx == 4);
        CHECK(h.beam_x_px == 2.0);
        JFJochCBFReader reader;
        REQUIRE_NOTHROW(reader.ReadFiles("malformed_00001.cbf"));
        JFJochReaderRawImage raw;
        CHECK(reader.ReadRawImage(0, raw));
    }
    // More pixels than there are bytes for, and a product that wraps around to the right number
    for (const auto &f: {file("#", "16000", "16000", "256000000"),
                         file("#", "4294967296", "4294967296", "0"),
                         file("#", "4294967297", "8589934592", "8589934592")}) {
        WriteText("malformed_00001.cbf", f);
        JFJochCBFReader reader;
        JFJochReaderRawImage raw;
        CHECK_THROWS_AS([&] { reader.ReadFiles("malformed_00001.cbf"); reader.ReadRawImage(0, raw); }(),
                        JFJochException);
    }
    remove("malformed_00001.cbf");
}

TEST_CASE("MalformedFiles_SweepLayout", "[portable]") {
    const auto frame = [](const std::string &path, double angle, double increment) {
        sweep::Frame f;
        f.path = path;
        f.angle_deg = angle;
        f.increment_deg = increment;
        f.distance_m = 0.1;
        f.wavelength_A = 1.0;
        return f;
    };
    // An angle no goniometer states: folding it into one turn is one step
    sweep::Place({frame("a_1.cbf", 0, 1), frame("a_2.cbf", 1e18, 1), frame("a_3.cbf", 1e200, 1)}, "test");
    CHECK_THROWS(sweep::Place({frame("a_1.cbf", 0, 1), frame("a_2.cbf", NAN, 1), frame("a_3.cbf", INFINITY, 1)}, "test"));
    // Stills named by a time stamp or by a hash are not numbered frames with a gap of billions
    const auto stills = sweep::Place({frame("a_1700000000000.cbf", 0, 0), frame("a_1700000100000.cbf", 0, 0),
                                      frame("a_1800000100000.cbf", 0, 0)}, "test");
    CHECK(stills.files.size() == 3);
    CHECK(sweep::Place({frame("a_1.cbf", 0, 0), frame("a_99999999999999999999999.cbf", 0, 0)}, "test").files.size() == 2);
}

TEST_CASE("MalformedFiles_CrystFELGeometry", "[CrystFELGeometry][portable]") {
    const std::string start = "clen = 0.1\nres = 10000\n";
    const std::string panel = "p/min_fs = 0\np/max_fs = 3\np/min_ss = 0\np/max_ss = 3\np/corner_x = -2\n"
                              "p/corner_y = -2\np/fs = x\np/ss = y\n";
    std::vector<std::string> ignored;
    WriteText("malformed.geom", start + panel);
    CHECK(crystfel::Read("malformed.geom", ignored).panels.size() == 1);
    for (const std::string more: {"p/min_fs = -5\n", "p/max_ss = -1\n", "p/min_ss = 4\n", "p/max_fs = 1e300\n",
                                  "p/corner_x = here\n", "p/corner_x = nan\n", "mask_good = none\n"}) {
        WriteText("malformed.geom", start + panel + more);
        CHECK_THROWS_AS(crystfel::Read("malformed.geom", ignored), JFJochException);
    }
    // std::regex ran out of stack on a line this long
    WriteText("malformed.geom", start + panel + "p/fs = " + std::string(300000, '1') + "x\n");
    CHECK_THROWS_AS(crystfel::Read("malformed.geom", ignored), JFJochException);
    remove("malformed.geom");
}

TEST_CASE("MalformedFiles_XFEL", "[portable]") {
    RegisterHDF5Filter();
    const std::string name = "malformed.cxi", geom = "malformed_xfel.geom";
    const auto write = [&](const std::vector<hsize_t> &frames, const std::vector<hsize_t> &mask) {
        const hid_t f = H5Fcreate(name.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, H5P_DEFAULT);
        WriteEmptyDataset(f, "frames", H5T_NATIVE_INT16, frames);
        WriteEmptyDataset(f, "mask", H5T_NATIVE_UINT16, mask);
        H5Fclose(f);
    };
    const auto read = [&](const std::string &more) {
        WriteText(geom, "clen = 0.1\nres = 10000\nphoton_energy = 9000\ndata = /frames\ndim0 = %\ndim1 = ss\ndim2 = fs\n"
                        "p/min_fs = 0\np/max_fs = 3\np/min_ss = 0\np/max_ss = 3\np/corner_x = -2\np/corner_y = -2\n"
                        "p/fs = x\np/ss = y\n" + more);
        JFJochXFELReader reader;
        reader.ReadFiles({name}, geom, {});
        reader.LoadImage(0);
    };
    write({2, 4, 4}, {2, 4, 4});
    CHECK_NOTHROW(read(""));
    // A panel so far away that its pixels have no whole number left, and one whose place is no number
    CHECK_THROWS_AS(read("p/corner_x = 1e18\n"), JFJochException);
    CHECK_THROWS_AS(read("p/clen = 0\n"), JFJochException);
    CHECK_THROWS_AS(read("p/ss = 1e9y\n"), JFJochException);
    // Frames and shots that are only stated
    write({2, 1ULL << 33, 1ULL << 33}, {2, 4, 4});
    CHECK_THROWS_AS(read(""), JFJochException);
    write({1ULL << 40, 4, 4}, {2, 4, 4});
    CHECK_THROWS_AS(read(""), JFJochException);
    // The limit of a 64-bit pixel type is not one of an int64_t once it is a double
    {
        const hid_t f = H5Fopen(name.c_str(), H5F_ACC_RDWR, H5P_DEFAULT);
        H5Ldelete(f, "frames", H5P_DEFAULT);
        WriteEmptyDataset(f, "frames", H5T_NATIVE_INT64, {2, 4, 4});
        H5Fclose(f);
        JFJochXFELReader reader;
        CHECK_NOTHROW(reader.ReadFiles({name}, geom, {}));
        CHECK_THROWS_AS(reader.LoadImage(0), JFJochException);   // such pixels are not supported
    }
    // A mask with fewer planes than there are frames
    write({3, 4, 4}, {1, 4, 4});
    CHECK_NOTHROW(read(""));
    remove(name.c_str());
    remove(geom.c_str());
}

TEST_CASE("MalformedFiles_HDF5_Images", "[HDF5][portable]") {
    const std::string name = "malformed_master.h5";
    WriteMaster(name, [](HDF5File &) {});
    CheckReads(name);
    // Images that are only stated: too many of them, and too large
    for (const std::vector<hsize_t> &dims: {std::vector<hsize_t>{1ULL << 40, NY, NX},
                                            std::vector<hsize_t>{NIMAGES, 1ULL << 31, 1ULL << 31},
                                            std::vector<hsize_t>{NIMAGES, 1ULL << 33, 1ULL << 33}}) {
        WriteMaster(name, [&](HDF5File &f) { WriteEmptyDataset(f.GetID(), "/entry/data/data", H5T_NATIVE_UINT16, dims); },
                    false);
        JFJochHDF5Reader reader;
        CHECK_THROWS_AS(reader.ReadFile(name), JFJochException);
    }
    // The number of images from a scalar
    WriteMaster(name, [](HDF5File &f) {
        HDF5Group(f, "/entry/detector").SaveScalar("number", 3);
        HDF5Group specific(f, "/entry/instrument/detector/detectorSpecific");
        specific.SaveScalar("x_pixels_in_detector", 8);
        specific.SaveScalar("y_pixels_in_detector", 6);
    }, false);
    {
        JFJochHDF5Reader reader;
        CHECK_THROWS_AS(reader.ReadFile(name), JFJochException);
    }
    // A later data file with images of another size
    for (int i = 1; i <= 2; i++) {
        HDF5File data("malformed_00000" + std::to_string(i) + ".h5");
        data.SaveVector("/data", std::vector<uint16_t>(NY * NX * i, 5), {1, NY * i, NX});
    }
    WriteMaster(name, [](HDF5File &f) {
        HDF5Group data(f, "/entry/data");
        data.ExternalLink("malformed_000001.h5", "/data", "data_000001");
        data.ExternalLink("malformed_000002.h5", "/data", "data_000002");
    }, false);
    {
        JFJochHDF5Reader reader;
        REQUIRE_NOTHROW(reader.ReadFile(name));
        JFJochReaderRawImage raw;
        CHECK(reader.ReadRawImage(0, raw));
        CHECK_THROWS_AS(reader.ReadRawImage(1, raw), JFJochException);
    }
    for (const char *f: {"malformed_master.h5", "malformed_000001.h5", "malformed_000002.h5"})
        remove(f);
}

TEST_CASE("MalformedFiles_HDF5_Metadata", "[HDF5][portable]") {
    const std::string name = "malformed_meta_master.h5";
    // One row of azimuthal bins, stated as a vector, beside their angles
    WriteMaster(name, [](HDF5File &f) {
        HDF5Group azint(f, "/entry/azint");
        azint.SaveVector("bin_to_q", std::vector<float>{1, 2, 3});
        azint.SaveVector("bin_to_phi", std::vector<float>{0, 0, 0});
    });
    CheckReads(name);
    {
        JFJochHDF5Reader reader;
        reader.ReadFile(name);
        CHECK(reader.GetDataset()->az_int_bin_to_phi.size() == 3);
    }
    // Times that are no times
    WriteMaster(name, [](HDF5File &f) {
        HDF5Group detector(f, "/entry/instrument/detector");
        detector.SaveScalar("count_time", INFINITY);
        detector.SaveScalar("frame_time", NAN);
    });
    CheckReads(name);
    // More spots than the arrays hold
    WriteMaster(name, [](HDF5File &f) {
        HDF5Group mx(f, "/entry/MX");
        mx.SaveVector("nPeaks", std::vector<uint32_t>{4000000000u, 4000000000u});
        for (const char *column: {"peakXPosRaw", "peakYPosRaw", "peakTotalIntensity"})
            mx.SaveVector(column, std::vector<float>(4, 1.0f), {2, 2});
    });
    {
        JFJochHDF5Reader reader;
        REQUIRE_NOTHROW(reader.ReadFile(name));
        CHECK_THROWS_AS(reader.ReadSpots(0), JFJochException);
    }
    // A dataset without elements where a value is expected
    // Elements that are only stated, each in a chunk of its own: 4 kB of memory for every one of them
    WriteMaster(name, [](HDF5File &f) {
        WriteEmptyDataset(f.GetID(), "/entry/sample_empty", H5T_NATIVE_FLOAT, {0});
        WriteEmptyDataset(f.GetID(), "/entry/sample_chunks", H5T_NATIVE_FLOAT, {8000000});
        WriteEmptyDataset(f.GetID(), "/entry/sample_few", H5T_NATIVE_FLOAT, {1000});
    });
    {
        HDF5ReadOnlyFile file(name);
        CHECK(file.ReadVector<float>("/entry/sample_empty").empty());
        CHECK(file.ReadVector<float>("/entry/sample_few").size() == 1000);
        CHECK_THROWS_AS(file.ReadVector<float>("/entry/sample_chunks"), JFJochException);
        CHECK_THROWS_AS(file.ReadVector<float>("/entry/sample_chunks", {0}, {8000000}), JFJochException);
    }
    remove(name.c_str());
}

TEST_CASE("MalformedFiles_HDF5_ReflectionTable", "[HDF5][portable]") {
    const std::string name = "malformed_refl_master.h5";
    const auto write = [&](const std::vector<uint64_t> &offset, bool columns) {
        WriteMaster(name, [&](HDF5File &f) {
            HDF5Group refl(f, "/entry/reflections");
            refl.SaveVector("image_reflection_offset", offset);
            refl.SaveVector("image_reflection_count", std::vector<uint32_t>{2, 2});
            if (!columns)
                return;
            for (const char *c: {"h", "k", "l"})
                refl.SaveVector(c, std::vector<int32_t>{1, 2, 3, 4});
            for (const char *c: {"observed_frame", "d", "int_sum", "int_err", "predicted_x", "predicted_y",
                                 "background_mean"})
                refl.SaveVector(c, std::vector<float>{1, 2, 3, 4});
        });
    };
    const auto read = [&] {
        JFJochHDF5Reader reader;
        reader.ReadFile(name);
        return reader.ReadReflections(0, {}, false);
    };
    write({0, 2}, true);
    const auto r = read();
    REQUIRE(r.size() == 2);
    REQUIRE(r[1].reflections.size() == 2);
    CHECK(r[1].reflections[0].h == 3);
    write({0, 100}, true);
    CHECK_THROWS_AS(read(), JFJochException);
    write({0, UINT64_MAX - 1}, true);
    CHECK_THROWS_AS(read(), JFJochException);
    write({0, 2}, false);
    CHECK_THROWS_AS(read(), JFJochException);
    remove(name.c_str());
}

TEST_CASE("MalformedFiles_HDF5_Modules", "[HDF5][portable]") {
    const std::string name = "malformed_modules_master.h5";
    const auto direction = [](HDF5Group &module, const std::string &axis, const std::vector<double> &vector) {
        const auto ds = module.SaveScalar(axis, 75e-6);
        ds->Units("m");
        ds->Attr("vector", vector);
        ds->Attr("transformation_type", std::string("translation"));
        ds->Attr("offset", std::vector<double>{0, 0, 0});
    };
    // Modules that cannot be on the image are left out
    for (const std::vector<int64_t> &size: {std::vector<int64_t>{-3, 8}, std::vector<int64_t>{INT64_MAX, INT64_MAX}}) {
        WriteMaster(name, [&](HDF5File &f) {
            for (const char *m: {"module_0", "module_1"}) {
                HDF5Group module(f, std::string("/entry/instrument/detector/") + m);
                module.SaveVector("data_origin", std::vector<int64_t>{m[7] == '0' ? 0 : 3, 1});
                module.SaveVector("data_size", size);
                direction(module, "fast_pixel_direction", {-1, 0, 0});
                direction(module, "slow_pixel_direction", {0, -1, 0});
            }
        });
        CheckReads(name);
        JFJochHDF5Reader reader;
        reader.ReadFile(name);
        CHECK(reader.GetDataset()->experiment.GetModules().empty());
    }
    // The beam centre from a module whose vectors and origin are too short
    WriteMaster(name, [&](HDF5File &f) {
        HDF5Group module(f, "/entry/instrument/detector/module");
        module.SaveVector("data_origin", std::vector<int64_t>{0});
        module.SaveVector("data_size", std::vector<int64_t>{6, 8});
        direction(module, "fast_pixel_direction", {-1});
        direction(module, "slow_pixel_direction", {0, -1, 0});
    });
    Replace(name, "/entry/instrument/detector/beam_center_x");
    JFJochHDF5Reader reader;
    CHECK_THROWS_AS(reader.ReadFile(name), JFJochException);
    remove(name.c_str());
}

TEST_CASE("MalformedFiles_VirtualMapping", "[HDF5][portable]") {
    HDF5VirtualDatasetMapping m;
    m.virtual_start = {10};
    m.virtual_stride = {4};
    m.virtual_count = {H5S_UNLIMITED};
    m.virtual_block = {2};
    m.source_start = {100};
    m.source_stride = {1};
    m.source_count = {1};
    m.source_block = {H5S_UNLIMITED};
    CHECK_FALSE(m.ContainsVirtualImage(9));
    CHECK(m.ContainsVirtualImage(11));
    CHECK_FALSE(m.ContainsVirtualImage(12));   // walked through every one of an unlimited count
    CHECK(m.SourceImage(10) == 100);
    CHECK(m.SourceImage(15) == 103);
    m.virtual_count = {2};
    CHECK(m.ContainsVirtualImage(15));
    CHECK_FALSE(m.ContainsVirtualImage(18));
}

TEST_CASE("MalformedFiles_Gunzip", "[portable]") {
    const std::string member = Gzip(std::string(64 * 1024 * 1024, 'a'));
    std::string bomb;
    for (int i = 0; i < 17; i++)
        bomb += member;
    CHECK_THROWS(Gunzip(reinterpret_cast<const uint8_t *>(bomb.data()), bomb.size()));
    CHECK(Gunzip(reinterpret_cast<const uint8_t *>(member.data()), member.size()).size() == 64 * 1024 * 1024);
}

TEST_CASE("MalformedFiles_DetectorSize", "[portable]") {
    CHECK_NOTHROW(DetectorGeometryFixed(16384, 16384));
    CHECK_THROWS_AS(DetectorGeometryFixed(16385, 16384), JFJochException);
    CHECK_THROWS_AS(DetectorGeometryFixed(1LL << 40, 1LL << 40), JFJochException);
}

TEST_CASE("MalformedFiles_MTZ", "[portable]") {
    gemmi::Mtz mtz(true);
    mtz.spacegroup = gemmi::find_spacegroup_by_name("P 1");
    mtz.set_cell_for_all({40, 50, 60, 90, 90, 90});
    mtz.add_dataset("x");
    mtz.add_column("IMEAN", 'J', -1, -1, false);
    mtz.add_column("SIGIMEAN", 'Q', -1, -1, false);
    mtz.nreflections = 1;
    mtz.data = {1, 2, 3, 10, 1};
    mtz.history = {"   a line that starts with blanks"};
    const auto text = [&] {
        std::string s;
        mtz.write_to_string(s);
        return s;
    };
    const std::string good = text();
    const auto refl = ParseRugnuxReflections(good, "x.mtz");
    REQUIRE(refl.reflections.size() == 1);
    CHECK(refl.reflections[0].l == 3);
    // The header's position, in words, is the second word of the file
    for (const int32_t position: {0, 5, -7, INT32_MAX}) {
        std::string bad = good;
        std::memcpy(bad.data() + 4, &position, 4);
        CHECK_THROWS(ParseRugnuxReflections(bad, "x.mtz"));
    }
    mtz.data = {1, 2, 1e30f, 10, 1};
    CHECK_THROWS(ParseRugnuxReflections(text(), "x.mtz"));
    WriteText("malformed.mtz", text());
    CHECK_THROWS(LoadReferenceMtz("malformed.mtz", {}));
    remove("malformed.mtz");
}

TEST_CASE("MalformedFiles_MTZ_Batches", "[portable]") {
    gemmi::Mtz mtz(true);
    mtz.spacegroup = gemmi::find_spacegroup_by_name("P 1");
    mtz.set_cell_for_all({40, 50, 60, 90, 90, 90});
    mtz.add_column("M/ISYM", 'Y', -1, -1, false);
    mtz.add_column("BATCH", 'B', -1, -1, false);
    mtz.nreflections = 1;
    mtz.data = {1, 2, 3, 1, 1};
    for (int i = 0; i < 1500; i++)
        mtz.batches.emplace_back().number = i + 1;
    std::string text;
    mtz.write_to_string(text);
    gemmi::Mtz back;
    gemmi::MemoryStream good_stream(text.data(), text.size());
    back.read_stream(good_stream, true);
    REQUIRE(back.batches.size() == 1500);
    CHECK(back.batches[1499].number == 1500);

    // Ten million batches with 1500 headers behind them
    const size_t ncol = text.find("NCOL");
    REQUIRE(ncol != std::string::npos);
    std::string line = "NCOL        5            1 10000000";
    line.resize(80, ' ');
    text.replace(ncol, 80, line);
    gemmi::Mtz bad;
    gemmi::MemoryStream bad_stream(text.data(), text.size());
    CHECK_THROWS(bad.read_stream(bad_stream, true));
    CHECK(bad.batches.size() <= 1500);
}

TEST_CASE("MalformedFiles_PDB", "[portable]") {
    const std::string atom =
            "ATOM      1  CA  ALA A   1      11.000  12.000  13.000  1.00 20.00           C  \n";
    const std::string cell = "CRYST1   40.000   50.000   60.000  90.00  90.00  90.00 P 1           1          \n";
    // Records cut short are read as far as they go
    for (const std::string record: {"CISPEP   1 ALA A    1", "REMARK   2 RESOLUTION.", "REMARK   2 RESOLUTION. ",
                                    "LINK         CA", "SSBOND   1 CYS"})
        CHECK(ParseRugnuxModel(record + "\n" + cell + atom + record, "x.pdb", "").structure.models.size() == 1);
}
