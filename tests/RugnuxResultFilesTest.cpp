// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <catch2/catch_all.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>

#include <gemmi/mtz.hpp>
#include <gemmi/mmread_gz.hpp>
#include <gemmi/pdb.hpp>        // read_pdb_string
#include <gemmi/calculate.hpp>  // count_atom_sites
#include <gemmi/polyheur.hpp>   // setup_entities
#include <gemmi/read_cif.hpp>   // cif::read_string
#include <gemmi/to_cif.hpp>
#include <gemmi/to_mmcif.hpp>
#include <gemmi/to_pdb.hpp>
#include <nlohmann/json.hpp>

#include "../image_analysis/structure_refinement/ModelGrid.h"   // UseElectronFormFactors
#include "../common/Definitions.h"
#include "../common/DiffractionExperiment.h"
#include "../common/GitInfo.h"
#include "../common/Logger.h"
#include "../image_analysis/WriteReflections.h"
#include "../image_analysis/structure_refinement/DensityBlobs.h"
#include "../image_analysis/structure_refinement/ModelValidation.h"        // ExpandStrictNcs
#include "../image_analysis/structure_refinement/MolecularReplacement.h"   // AssembleCopies
#include "../frame_serialize/CBORStream2Serializer.h"
#include "../frame_serialize/CBORStream2Deserializer.h"
#include "../frame_serialize/tinycbor/cbor.h"
#include "../writer/WriteModel.h"
#include "../writer/WriteRugnuxFiles.h"
#include "../writer/RugnuxResultBlocks.h"
#include "../rugnux/ResultReport.h"
#include "../rugnux/RugnuxOutputFiles.h"
#include "SyntheticMergedReflections.h"

namespace {
    constexpr UnitCell TEST_CELL{47.0f, 47.0f, 63.0f, 90.0f, 90.0f, 90.0f};

    std::string ReadFile(const std::string &path) {
        std::ifstream f(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    }

    std::vector<std::string> Labels(const gemmi::Mtz &mtz) {
        std::vector<std::string> v;
        for (const auto &c : mtz.columns)
            v.push_back(c.label);
        return v;
    }

    // A small model with what a placed model carries: two chains, a ligand, a water, an alternate
    // conformation, an anisotropic atom, an insertion code and a charge.
    gemmi::Structure TestModel() {
        gemmi::Structure st;
        st.name = "test";
        st.cell = TEST_CELL;
        st.spacegroup_hm = "P 43 21 2";
        gemmi::Model &m = st.models.emplace_back(1);
        double x = 1.0;
        auto add_atom = [&x](gemmi::Residue &r, const std::string &name, const char *el, char altloc = 0) {
            gemmi::Atom &a = r.atoms.emplace_back();
            a.name = name;
            a.element = gemmi::Element(el);
            a.altloc = altloc;
            a.pos = gemmi::Position(x, 2.0 * x + 0.123, 3.0 * x - 0.456);
            a.b_iso = 15.0f + static_cast<float>(x);
            a.occ = altloc ? 0.5f : 1.0f;
            x += 1.37;
            return &a;
        };
        for (const std::string chain : {"A", "B"}) {
            gemmi::Chain &ch = m.chains.emplace_back(chain);
            for (int i = 1; i <= 3; i++) {
                gemmi::Residue &r = ch.residues.emplace_back(gemmi::ResidueId{gemmi::SeqId(i, i == 3 ? 'A' : ' '), {}, "ALA"});
                r.het_flag = 'A';
                add_atom(r, "N", "N");
                add_atom(r, "CA", "C");
                add_atom(r, "C", "C");
                add_atom(r, "O", "O");
                add_atom(r, "CB", "C", 'A');
                add_atom(r, "CB", "C", 'B');
            }
        }
        gemmi::Residue &zn = m.chains[0].residues.emplace_back(gemmi::ResidueId{gemmi::SeqId(101, ' '), {}, "ZN"});
        zn.het_flag = 'H';
        gemmi::Atom *a = add_atom(zn, "ZN", "Zn");
        a->charge = 2;
        a->aniso = {0.2f, 0.25f, 0.3f, 0.01f, -0.02f, 0.03f};
        gemmi::Residue &w = m.chains[1].residues.emplace_back(gemmi::ResidueId{gemmi::SeqId(201, ' '), {}, "HOH"});
        w.het_flag = 'H';
        add_atom(w, "O", "O");
        st.setup_cell_images();
        return st;
    }

    // What jfjoch_writer adds to a file rugnux writes: Jungfraujoch beside Rugnux as the software that made it.
    MtzTable WithJungfraujoch(MtzTable table) {
        if (table.history.empty())
            table.history.push_back("From Rugnux " + jfjoch_version());
        table.history.insert(table.history.begin() + 1, "From Jungfraujoch " + jfjoch_version() + ", data collection");
        return table;
    }

    // And to the record of a model file (WritePlacedModel's `record`).
    ModelRecord WithJungfraujoch(ModelRecord record) {
        record.software.push_back({.name = "Jungfraujoch", .version = jfjoch_version(),
                                   .classification = gemmi::SoftwareItem::DataCollection});
        return record;
    }

    // A refinement's result as far as a model file's record reads it (RugnuxModelRecord), to more digits than are
    // written.
    RefinementResult TestRefinement() {
        RefinementResult rf;
        rf.ok = true;
        rf.d_min = 1.8049;
        rf.score.shells.resize(2);
        rf.score.shells[0].d_max = 29.996;
        rf.score.n_work = 1900;
        rf.score.n_free = 100;
        rf.score.r_work = 0.23454;
        rf.score.r_free = 0.27886;
        return rf;
    }

    // TestModel() as a deposited entry describes itself: the entry's ID, date and authors, the experiment and the
    // crystal it was measured on, the statistics and the software of its refinement, a biological assembly, and TLS
    // groups. Every value is made up, and no two are alike, so that each can be looked for in a written file.
    const char *const DEPOSITION_TEXT[] = {"7ZZZ", "BEAMLINE77", "DETECTOR77", "REDUCTION77", "REFINER77",
                                           "STARTING77", "0.2097", "0.1873", "4321", "0.0456", "VAPOR77",
                                           "A TEST PEPTIDE", "AT BEAMLINE 77"};

    gemmi::Structure DepositedModel() {
        gemmi::Structure st = TestModel();
        st.name = "7ZZZ";
        st.info["_entry.id"] = "7ZZZ";
        st.info["_pdbx_database_status.recvd_initial_deposition_date"] = "2001-02-03";
        st.info["_struct.title"] = "A TEST PEPTIDE";
        st.info["_struct_keywords.pdbx_keywords"] = "TEST PROTEIN";
        st.info["_struct_keywords.text"] = "MEASURED AT BEAMLINE 77";
        st.info["_exptl.method"] = "X-RAY DIFFRACTION";
        st.info["_cell.Z_PDB"] = "8";
        st.resolution = 1.234;
        st.meta.authors = {"Depositor, A."};
        gemmi::CrystalInfo &crystal = st.meta.crystals.emplace_back();
        crystal.id = "1";
        crystal.description = "VAPOR77";
        gemmi::DiffractionInfo &diffraction = crystal.diffractions.emplace_back();
        diffraction.id = "1";
        diffraction.beamline = "BEAMLINE77";
        diffraction.detector_make = "DETECTOR77";
        gemmi::ExperimentInfo &experiment = st.meta.experiments.emplace_back();
        experiment.method = "X-RAY DIFFRACTION";
        experiment.diffraction_ids = {"1"};
        experiment.unique_reflections = 54321;
        experiment.reflections.r_merge = 0.0456;
        st.meta.software.push_back({.name = "REDUCTION77", .classification = gemmi::SoftwareItem::DataReduction});
        st.meta.software.push_back({.name = "REFINER77", .classification = gemmi::SoftwareItem::Refinement});
        st.meta.solved_by = "MOLECULAR REPLACEMENT";
        st.meta.starting_model = "STARTING77";
        gemmi::RefinementInfo &refinement = st.meta.refinement.emplace_back();
        refinement.id = "X-RAY DIFFRACTION";
        refinement.resolution_high = 1.23;
        refinement.resolution_low = 45.6;
        refinement.rfree_set_count = 4321;
        refinement.r_work = 0.1873;
        refinement.r_free = 0.2097;
        gemmi::TlsGroup &tls = refinement.tls_groups.emplace_back();
        tls.id = "1";
        tls.num_id = 1;
        tls.selections.push_back({"A", gemmi::SeqId(1, ' '), gemmi::SeqId(3, 'A'), ""});
        tls.origin = gemmi::Position(1, 2, 3);
        tls.T = {0.11, 0.12, 0.13, 0.01, 0.02, 0.03};
        tls.L = {1.1, 1.2, 1.3, 0.1, 0.2, 0.3};
        tls.S = gemmi::Mat33(0.01, 0.02, 0.03, 0.04, 0.05, 0.06, 0.07, 0.08, -0.06);
        gemmi::Assembly &assembly = st.assemblies.emplace_back("1");
        assembly.author_determined = true;
        assembly.oligomeric_details = "TETRAMERIC";
        gemmi::Assembly::Gen &gen = assembly.generators.emplace_back();
        gen.chains = {"A", "B"};
        gen.operators.emplace_back().name = "1";
        return st;
    }

    // What a PDB file of the entry says in its REMARKs, as gemmi keeps them for a model read from one.
    const char *const DEPOSITION_REMARKS[] = {
        "REMARK   2 RESOLUTION.    1.23 ANGSTROMS.",
        "REMARK   3   PROGRAM     : REFINER77",
        "REMARK   3  DATA USED IN REFINEMENT.",
        "REMARK   3   RESOLUTION RANGE HIGH (ANGSTROMS) : 1.23",
        "REMARK   3   R VALUE            (WORKING SET) : 0.1873",
        "REMARK   3   FREE R VALUE                     : 0.2097",
        "REMARK   3   FREE R VALUE TEST SET COUNT      : 4321",
        "REMARK   3  TLS DETAILS",
        "REMARK   3   NUMBER OF TLS GROUPS  :    1",
        "REMARK   3   TLS GROUP :     1",
        "REMARK   3    NUMBER OF COMPONENTS GROUP :    1",
        "REMARK   3    COMPONENTS        C SSSEQI   TO  C SSSEQI",
        "REMARK   3    RESIDUE RANGE :    A     1        A    3A",
        "REMARK   3    ORIGIN FOR THE GROUP (A):   1.0000   2.0000   3.0000",
        "REMARK   3    T TENSOR",
        "REMARK   3      T11:   0.1100 T22:   0.1200",
        "REMARK   3      T33:   0.1300 T12:   0.0100",
        "REMARK   3      T13:   0.0200 T23:   0.0300",
        "REMARK   3    L TENSOR",
        "REMARK   3      L11:   1.1000 L22:   1.2000",
        "REMARK   3      L33:   1.3000 L12:   0.1000",
        "REMARK   3      L13:   0.2000 L23:   0.3000",
        "REMARK   3    S TENSOR",
        "REMARK   3      S11:   0.0100 S12:   0.0200 S13:   0.0300",
        "REMARK   3      S21:   0.0400 S22:   0.0500 S23:   0.0600",
        "REMARK   3      S31:   0.0700 S32:   0.0800 S33:  -0.0600",
        "REMARK 200  BEAMLINE                       : BEAMLINE77",
        "REMARK 200  DETECTOR MANUFACTURER          : DETECTOR77",
        "REMARK 200  R MERGE                    (I) : 0.0456",
        "REMARK 200 DATA SCALING SOFTWARE          : REDUCTION77",
        "REMARK 200 STARTING MODEL: STARTING77",
        "REMARK 280 CRYSTALLIZATION CONDITIONS: VAPOR77",
        "REMARK 290   SMTRY1   1  1.000000  0.000000  0.000000        1.23000",
        "REMARK 350 AUTHOR DETERMINED BIOLOGICAL UNIT: TETRAMERIC",
        "REMARK 465     ALA A     0",
        "REMARK 500  ALA A   2       -77.77    177.77",
        "REMARK 800 SITE_DESCRIPTION: BINDING SITE FOR RESIDUE ZN A 101"};
}

TEST_CASE("RugnuxResultFiles: rugnux's outputs -> END blocks -> CBOR -> writer, byte for byte", "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string original = (dir / "rugnux").string();
    const std::string written = (dir / "writer").string();

    // About the size of a standard-crystal run (~25k reflections), with an anomalous split.
    jfjoch_test::SyntheticMergeParams params;
    params.true_space_group = "P 43 21 2";
    params.twin_supergroup = "P 43 21 2";
    params.d_min_A = 2.25;
    auto reflections = jfjoch_test::GenerateSyntheticMerged(params);
    for (size_t i = 0; i < reflections.size(); i++) {
        auto &r = reflections[i];
        r.I_plus = r.I * 1.01f; r.sigma_plus = r.sigma * 1.4f;
        r.F_plus = std::sqrt(std::max(r.I, 1.0f)); r.sigmaF_plus = 0.1f;
        if (i % 7 != 0) {
            r.I_minus = r.I * 0.99f; r.sigma_minus = r.sigma * 1.4f;
            r.F_minus = std::sqrt(std::max(r.I, 1.0f)); r.sigmaF_minus = 0.12f;
        }
        r.rfree_flag = (i % 20 == 0);
    }
    DiffractionExperiment experiment;
    experiment.IncidentEnergy_keV(12.7f);
    experiment.SpaceGroupNumber(96);
    experiment.SetUnitCell(TEST_CELL);
    OutputProvenance provenance;
    provenance.command_line = "rugnux -N 8 input_master.h5";
    provenance.input_file = "/some/where/input_master.h5";
    // The files as rugnux writes them from its outputs (RugnuxOutputFiles.cpp), and the same outputs as the
    // broker puts them in the END message (JFJochReceiverRugnuxRotation::AddToEndMessage).
    EndMessage end{};
    end.max_image_number = 100;
    end.merged = MergedMtzTable(reflections, TEST_CELL, experiment, provenance);
    WriteMtz(WithJungfraujoch(*end.merged), original + ".mtz");

    // Map coefficients as model validation lays them out (ModelMaps::coefficients).
    MtzTable maps;
    maps.unit_cell = TEST_CELL;
    maps.space_group_name = "P 43 21 2";
    maps.datasets = {{"HKL_base", "HKL_base", "HKL_base", 0.0f},
                     {"model_validation", "model_validation", "model_validation", experiment.GetWavelength_A()}};
    for (const auto &[label, type] : std::vector<std::pair<const char *, char>>{
             {"H", 'H'}, {"K", 'H'}, {"L", 'H'}, {"FP", 'F'}, {"FC", 'F'}, {"PHIC", 'P'}, {"FWT", 'F'},
             {"PHWT", 'P'}, {"DELFWT", 'F'}, {"PHDELWT", 'P'}, {"FOM", 'W'}, {"FREE", 'I'}})
        maps.columns.push_back({label, type, type == 'H' ? 0 : 1, {}});
    for (size_t i = 0; i < reflections.size(); i++) {
        const float phi = static_cast<float>((i * 37) % 360);
        const float row[] = {static_cast<float>(reflections[i].h), static_cast<float>(reflections[i].k),
                             static_cast<float>(reflections[i].l), reflections[i].F, reflections[i].F * 0.9f, phi,
                             reflections[i].F * 1.1f, phi, reflections[i].F * 0.1f, phi, 0.8f,
                             reflections[i].rfree_flag ? 0.0f : 1.0f};
        for (size_t c = 0; c < maps.columns.size(); c++)
            maps.columns[c].values.push_back(row[c]);
    }
    WriteMtz(WithJungfraujoch(maps), original + "_maps.mtz");
    end.map_coefficients = maps;

    WritePlacedModel(TestModel(), TEST_CELL, experiment.GetSpaceGroupOrP1(), original, logger,
                     WithJungfraujoch(RugnuxModelRecord(false, true)));
    end.placed_model = PlacedModelFromStructure(TestModel(), TEST_CELL, experiment.GetSpaceGroupOrP1().xhm(),
                                                RugnuxModelRecord(false, true));
    REQUIRE(end.merged->columns.size() == 19);   // with the anomalous columns and the three N
    CHECK(end.merged->columns[0].values.size() == reflections.size());
    CHECK(end.placed_model->atom_name.size() == 2 * 3 * 6 + 2);

    std::vector<uint8_t> buffer(MESSAGE_SIZE_FOR_START_END);
    CBORStream2Serializer serializer(buffer.data(), buffer.size());
    REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
    std::cout << "END message with " << reflections.size() << " merged reflections, as many map coefficients and "
              << end.placed_model->atom_name.size() << " atoms: " << serializer.GetBufferSize() << " bytes" << std::endl;
    auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
    REQUIRE(deserialized);
    REQUIRE(deserialized->end_message);
    const EndMessage &out = *deserialized->end_message;
    REQUIRE(out.merged);
    REQUIRE(out.map_coefficients);
    REQUIRE(out.placed_model);
    CHECK(out.merged->history == end.merged->history);
    CHECK(out.placed_model->x == end.placed_model->x);

    WriteRugnuxResultFiles(out, written, false, logger);

    CHECK(ReadFile(written + ".mtz") == ReadFile(original + ".mtz"));
    CHECK(ReadFile(written + "_maps.mtz") == ReadFile(original + "_maps.mtz"));
    CHECK(ReadFile(written + "_model.cif") == ReadFile(original + "_model.cif"));
    CHECK(ReadFile(written + "_model.pdb") == ReadFile(original + "_model.pdb"));

    const gemmi::Mtz mtz = gemmi::read_mtz_file(written + ".mtz");
    CHECK(Labels(mtz) == std::vector<std::string>{"H", "K", "L", "IMEAN", "SIGIMEAN", "N", "I(+)", "SIGI(+)", "I(-)",
                                                  "SIGI(-)", "N(+)", "N(-)", "F", "SIGF", "F(+)", "SIGF(+)", "F(-)",
                                                  "SIGF(-)", "FreeR_flag"});
    CHECK(mtz.nreflections == static_cast<int>(reflections.size()));
    CHECK(mtz.datasets.back().wavelength == Catch::Approx(experiment.GetWavelength_A()).epsilon(1e-5));
    const gemmi::Mtz maps_mtz = gemmi::read_mtz_file(written + "_maps.mtz");
    CHECK(Labels(maps_mtz) == std::vector<std::string>{"H", "K", "L", "FP", "FC", "PHIC", "FWT", "PHWT", "DELFWT",
                                                       "PHDELWT", "FOM", "FREE"});
    CHECK(maps_mtz.get_column_with_label("K")[5] == maps.columns[1].values[5]);
    CHECK(maps_mtz.get_column_with_label("PHWT")[5] == maps.columns[7].values[5]);
    CHECK(mtz.history.at(1) == "From Jungfraujoch " + jfjoch_version() + ", data collection");
    const gemmi::Structure st = gemmi::read_structure_gz(written + "_model.cif");
    CHECK(gemmi::count_atom_sites(st) == 2 * 3 * 6 + 2);
    REQUIRE(st.meta.software.size() == 4);   // Rugnux for the reduction, the scaling and the placement
    CHECK(st.meta.software[0].name == "Rugnux");
    CHECK(st.meta.software[3].name == "Jungfraujoch");

    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: an existing file is kept when overwrite is off", "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_overwrite";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string prefix = (dir / "run").string();

    EndMessage end{};
    DiffractionExperiment experiment;
    experiment.SpaceGroupNumber(96);
    end.merged = MergedMtzTable({MergedReflection{.h = 1, .k = 2, .l = 3, .I = 10, .sigma = 1, .F = 3, .sigmaF = 0.2}},
                                TEST_CELL, experiment, OutputProvenance{});

    { std::ofstream f(prefix + ".mtz"); f << "keep"; }
    WriteRugnuxResultFiles(end, prefix, false, logger);
    CHECK(ReadFile(prefix + ".mtz") == "keep");
    CHECK(!std::filesystem::exists(prefix + ".mtz.tmp"));

    WriteRugnuxResultFiles(end, prefix, true, logger);
    const gemmi::Mtz mtz = gemmi::read_mtz_file(prefix + ".mtz");
    CHECK(mtz.nreflections == 1);
    CHECK(Labels(mtz) == std::vector<std::string>{"H", "K", "L", "IMEAN", "SIGIMEAN", "N", "F", "SIGF", "FreeR_flag"});

    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: an MTZ table that describes no file is refused", "[rugnux_result_files]") {
    const std::string path = (std::filesystem::temp_directory_path() / "rugnux_result_files_refused.mtz").string();
    DiffractionExperiment experiment;
    experiment.SpaceGroupNumber(96);
    const MtzTable good = MergedMtzTable({MergedReflection{.h = 1, .k = 2, .l = 3, .I = 10, .sigma = 1, .F = 3,
                                                           .sigmaF = 0.2}},
                                         TEST_CELL, experiment, OutputProvenance{});
    REQUIRE_NOTHROW(WriteMtz(good, path));

    MtzTable short_column = good;
    short_column.columns.back().values.clear();
    CHECK_THROWS(WriteMtz(short_column, path));

    MtzTable no_dataset = good;
    no_dataset.columns.back().dataset_id = 2;
    CHECK_THROWS(WriteMtz(no_dataset, path));

    MtzTable unknown_group = good;
    unknown_group.space_group_name = "not a group";
    CHECK_THROWS(WriteMtz(unknown_group, path));

    MtzTable bad_batch = good;
    bad_batch.batches.push_back({1, "Rugnux", std::vector<int32_t>(28, 0), std::vector<float>(156, 0.0f), {}});
    CHECK_THROWS(WriteMtz(bad_batch, path));

    std::filesystem::remove(path);
}

TEST_CASE("RugnuxResultFiles: a placed model block that describes no model is refused", "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const PlacedModelMessage good = PlacedModelFromStructure(TestModel(), TEST_CELL, "P 43 21 2");
    REQUIRE_NOTHROW(PlacedModelStructure(good));

    PlacedModelMessage short_field = good;
    short_field.b_iso.pop_back();
    CHECK_THROWS(PlacedModelStructure(short_field));

    PlacedModelMessage bad_aniso = good;
    bad_aniso.aniso.resize(5);
    CHECK_THROWS(PlacedModelStructure(bad_aniso));

    // The writer reports it and goes on: no file, no crash.
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_bad_model";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string prefix = (dir / "run").string();
    EndMessage end{};
    end.placed_model = short_field;
    REQUIRE_NOTHROW(WriteRugnuxResultFiles(end, prefix, false, logger));
    end.placed_model = good;
    end.placed_model->space_group_name = "not a group";
    REQUIRE_NOTHROW(WriteRugnuxResultFiles(end, prefix, false, logger));
    CHECK(!std::filesystem::exists(prefix + "_model.cif"));
    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: what the model is reaches _model.cif through the END block, its authors and software do not",
          "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_metadata";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string original = (dir / "rugnux").string();
    const std::string written = (dir / "writer").string();

    // A predicted model of a standard test protein (myoglobin), with entities, sequence references, authors and
    // software, as a model given to rugnux carries them.
    const gemmi::Structure st = gemmi::read_structure_gz("../../tools/battery/models/AF-P68082-F1-model_v6.cif");
    const gemmi::SpaceGroup &p1 = *gemmi::find_spacegroup_by_name("P 1");
    WritePlacedModel(st, TEST_CELL, p1, original, logger, WithJungfraujoch(RugnuxModelRecord(false, true)));

    EndMessage end{};
    end.placed_model = PlacedModelFromStructure(st, TEST_CELL, p1.xhm(), RugnuxModelRecord(false, true));
    std::vector<uint8_t> buffer(MESSAGE_SIZE_FOR_START_END);
    CBORStream2Serializer serializer(buffer.data(), buffer.size());
    REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
    auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
    REQUIRE(deserialized);
    REQUIRE(deserialized->end_message);
    WriteRugnuxResultFiles(*deserialized->end_message, written, false, logger);

    const std::string cif = ReadFile(written + "_model.cif");
    CHECK(cif == ReadFile(original + "_model.cif"));
    // What the broker serves at /rugnux/model.cif, but for the software row jfjoch_writer adds.
    CHECK(cif == PlacedModelMmcif(st, TEST_CELL, p1, WithJungfraujoch(RugnuxModelRecord(false, true))));
    for (const char *category : {"_entity_poly_seq.", "_struct_ref.", "_software.", "_struct_conf."})
        CHECK(cif.find(category) != std::string::npos);
    CHECK(cif.find("_audit_author.") == std::string::npos);
    CHECK(deserialized->end_message->placed_model->metadata_mmcif.find("_audit_author.") == std::string::npos);
    CHECK(ReadFile(written + "_model.pdb") == ReadFile(original + "_model.pdb"));
    const gemmi::Structure back = gemmi::read_structure_gz(written + "_model.cif");
    CHECK(gemmi::count_atom_sites(back) == gemmi::count_atom_sites(st));
    CHECK(back.entities.size() == st.entities.size());
    // the software the prediction came out of is not the software that made this file
    REQUIRE(back.meta.software.size() == 4);
    for (size_t i = 0; i < 3; i++)
        CHECK(back.meta.software[i].name == "Rugnux");
    CHECK(back.meta.software[3].name == "Jungfraujoch");

    std::filesystem::remove_all(dir);
}

namespace {
    // The model files under `prefix` hold `copies` of a one-chain polymer: chains A, B, ..., each an asym unit
    // (_struct_asym) of its own, all of the one entity.
    void CheckCopies(const std::string &prefix, size_t copies) {
        INFO(prefix << ", " << copies << " copies");
        gemmi::cif::Document doc = gemmi::cif::read_string(ReadFile(prefix + "_model.cif"));
        gemmi::cif::Block &block = doc.blocks.at(0);
        std::set<std::string> asym;
        for (auto row : block.find("_struct_asym.", {"id", "entity_id"})) {
            CHECK(asym.insert(row.str(0)).second);   // the category key
            CHECK(row.str(1) == block.find_values("_entity.id").str(0));
        }
        CHECK(asym.size() == copies);
        CHECK(block.find_values("_entity.id").length() == 1);
        std::set<std::string> atom_asym, chains, entities;
        std::set<std::pair<std::string, std::string>> asym_chain;   // label_asym_id, auth_asym_id
        for (auto row : block.find("_atom_site.", {"label_asym_id", "auth_asym_id", "label_entity_id"})) {
            atom_asym.insert(row.str(0));
            chains.insert(row.str(1));
            asym_chain.emplace(row.str(0), row.str(1));
            entities.insert(row.str(2));
        }
        CHECK(atom_asym == asym);
        CHECK(chains.size() == copies);
        CHECK(asym_chain.size() == copies);   // one to one
        CHECK(entities.size() == 1);
        const std::string names = "A,B,C";
        CHECK(block.find_values("_entity_poly.pdbx_strand_id").str(0) == names.substr(0, 2 * copies - 1));

        const gemmi::Structure cif = gemmi::read_structure_gz(prefix + "_model.cif");
        const gemmi::Structure pdb = gemmi::read_structure_gz(prefix + "_model.pdb");
        for (const gemmi::Structure *st : {&cif, &pdb}) {
            REQUIRE(st->models.at(0).chains.size() == copies);
            for (size_t i = 0; i < copies; i++) {
                CHECK(st->models[0].chains[i].name == std::string(1, static_cast<char>('A' + i)));
                CHECK(st->models[0].chains[i].residues.size() == st->models[0].chains[0].residues.size());
            }
        }
        const std::string text = ReadFile(prefix + "_model.pdb");
        size_t ter = 0;
        for (size_t at = text.find("\nTER"); at != std::string::npos; at = text.find("\nTER", at + 1))
            ter++;
        CHECK(ter == copies);
    }

    // `st` written as rugnux writes a placed model (under prefix + "rugnux") and as jfjoch_writer does from the END
    // block (prefix + "writer"): the same files.
    void WriteBothWays(const gemmi::Structure &st, const std::string &prefix, Logger &logger) {
        const gemmi::SpaceGroup &p1 = *gemmi::find_spacegroup_by_name("P 1");
        WritePlacedModel(st, TEST_CELL, p1, prefix + "rugnux", logger, WithJungfraujoch(RugnuxModelRecord(false, true)));
        EndMessage end{};
        end.placed_model = PlacedModelFromStructure(st, TEST_CELL, p1.xhm(), RugnuxModelRecord(false, true));
        std::vector<uint8_t> buffer(MESSAGE_SIZE_FOR_START_END);
        CBORStream2Serializer serializer(buffer.data(), buffer.size());
        REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
        auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
        REQUIRE(deserialized);
        REQUIRE(deserialized->end_message);
        WriteRugnuxResultFiles(*deserialized->end_message, prefix + "writer", false, logger);
        CHECK(ReadFile(prefix + "writer_model.cif") == ReadFile(prefix + "rugnux_model.cif"));
        CHECK(ReadFile(prefix + "writer_model.pdb") == ReadFile(prefix + "rugnux_model.pdb"));
    }
}

TEST_CASE("RugnuxResultFiles: the copies molecular replacement places are chains and asym units of their own, of one entity",
          "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_copies";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    // A predicted model of a standard test protein (myoglobin): as the mmCIF it comes as, with its entity and
    // label_asym_id, and as a PDB file holds it, with neither.
    RugnuxModel with_labels, without_labels;
    with_labels.structure = gemmi::read_structure_gz("../../tools/battery/models/AF-P68082-F1-model_v6.cif");
    with_labels.modelcif = true;
    std::ostringstream pdb;
    gemmi::write_pdb(with_labels.structure, pdb);
    without_labels.structure = gemmi::read_pdb_string(pdb.str(), "model");
    without_labels.structure.entities.clear();   // no SEQRES

    const gemmi::SpaceGroup &p1 = *gemmi::find_spacegroup_by_name("P 1");
    const gemmi::UnitCell cell(TEST_CELL.a, TEST_CELL.b, TEST_CELL.c, TEST_CELL.alpha, TEST_CELL.beta, TEST_CELL.gamma);
    int n = 0;
    for (const RugnuxModel *input : {&with_labels, &without_labels}) {
        const SearchModel model = PrepareSearchModel(*input);
        REQUIRE(model.failure_reason.empty());
        for (size_t copies : {2, 3}) {
            std::vector<gemmi::Structure> placed;
            for (size_t k = 0; k < copies; k++)
                placed.push_back(PlaceSearchModel(model, gemmi::Mat33(), gemmi::Fractional(0.3 * k, 0, 0), cell, p1));
            gemmi::Structure st = AssembleCopies(placed);
            // taken apart and put together again, as the search does between its steps
            st = AssembleCopies(SplitCopies(st, static_cast<int>(copies)));
            const std::string prefix = (dir / std::to_string(n++)).string();
            WriteBothWays(st, prefix, logger);
            CheckCopies(prefix + "rugnux", copies);
            CheckCopies(prefix + "writer", copies);
        }
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: the copies a strict NCS operator makes are chains and asym units of their own, of one entity",
          "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_ncs";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    gemmi::Structure with_labels = gemmi::read_structure_gz("../../tools/battery/models/AF-P68082-F1-model_v6.cif");
    std::ostringstream pdb;
    gemmi::write_pdb(with_labels, pdb);
    gemmi::Structure without_labels = gemmi::read_pdb_string(pdb.str(), "model");
    without_labels.entities.clear();   // no SEQRES
    int n = 0;
    for (gemmi::Structure *st : {&with_labels, &without_labels}) {
        // a link within the chain, for the copies' _struct_conn rows
        gemmi::Connection &link = st->connections.emplace_back();
        link.name = "covale1";
        link.type = gemmi::Connection::Covale;
        const gemmi::Chain &chain = st->models[0].chains[0];
        link.partner1 = gemmi::AtomAddress(chain.name, chain.residues[2], chain.residues[2].atoms[0].name);
        link.partner2 = gemmi::AtomAddress(chain.name, chain.residues[2], chain.residues[2].atoms[1].name);
        for (int k = 1; k <= 2; k++) {
            gemmi::Transform tr;
            tr.vec = gemmi::Vec3(40.0 * k, 0, 0);
            st->ncs.push_back({std::to_string(k + 1), false, tr});
        }
        ExpandStrictNcs(*st);
        const std::string prefix = (dir / std::to_string(n++)).string();
        WriteBothWays(*st, prefix, logger);
        CheckCopies(prefix + "rugnux", 3);
        CheckCopies(prefix + "writer", 3);
        gemmi::cif::Document doc = gemmi::cif::read_string(ReadFile(prefix + "rugnux_model.cif"));
        std::set<std::string> conn;
        for (const std::string &id : doc.blocks[0].find_values("_struct_conn.id"))
            CHECK(conn.insert(id).second);   // the category key
        CHECK(conn.size() == 3);
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: a deposited model's own statistics, experiment and identity are in none of the model files",
          "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_deposition";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const gemmi::SpaceGroup &sg = *gemmi::find_spacegroup_by_name("P 43 21 2");

    // The entry as its mmCIF and as its PDB file, and each read as a model given to rugnux is.
    gemmi::Structure deposited = DepositedModel();
    gemmi::setup_entities(deposited);
    {
        std::ofstream cif(dir / "deposited.cif");
        gemmi::cif::write_cif_to_stream(cif, gemmi::make_mmcif_document(deposited));
        for (const char *remark : DEPOSITION_REMARKS)
            deposited.raw_remarks.push_back(remark);
        std::ofstream pdb(dir / "deposited.pdb");
        gemmi::write_pdb(deposited, pdb);
    }
    for (const char *input : {"deposited.cif", "deposited.pdb"}) {
        const std::string input_text = ReadFile((dir / input).string());
        for (const char *text : DEPOSITION_TEXT) {
            INFO(input << " " << text);
            CHECK(input_text.find(text) != std::string::npos);
        }
        const gemmi::Structure model = gemmi::read_structure_gz((dir / input).string());
        // read, the entry's statistics are there: --mode refine chooses the free set by them (RunRefineOnly)
        REQUIRE(!model.meta.refinement.empty());
        CHECK(model.meta.refinement[0].rfree_set_count == 4321);
        CHECK(model.meta.refinement[0].resolution_high == Catch::Approx(1.23));

        // The placed and the refined model, as rugnux writes them and as jfjoch_writer does from the END block.
        const std::string offline = (dir / (std::string(input) + "_rugnux")).string();
        const std::string live = (dir / (std::string(input) + "_writer")).string();
        const RefinementResult rf = TestRefinement();
        WritePlacedModel(model, TEST_CELL, sg, offline, logger, RugnuxModelRecord(false, true));
        WritePlacedModel(model, TEST_CELL, sg, offline + "_refined", logger, RugnuxModelRecord(RugnuxModelRecord(false, true), rf));
        EndMessage end{};
        end.placed_model = PlacedModelFromStructure(model, TEST_CELL, sg.xhm(), RugnuxModelRecord(false, true));
        end.refined_model = PlacedModelFromStructure(model, TEST_CELL, sg.xhm(), RugnuxModelRecord(RugnuxModelRecord(false, true), rf));
        for (const char *text : DEPOSITION_TEXT)
            CHECK(end.placed_model->metadata_mmcif.find(text) == std::string::npos);
        std::vector<uint8_t> buffer(MESSAGE_SIZE_FOR_START_END);
        CBORStream2Serializer serializer(buffer.data(), buffer.size());
        REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
        auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
        REQUIRE(deserialized);
        REQUIRE(deserialized->end_message);
        WriteRugnuxResultFiles(*deserialized->end_message, live, false, logger);

        for (const std::string &prefix : {offline, live})
            for (const char *file : {"_model.cif", "_model.pdb", "_refined_model.cif", "_refined_model.pdb"}) {
                INFO(prefix << file);
                const std::string text = ReadFile(prefix + file);
                REQUIRE(!text.empty());
                for (const char *deposition_text : DEPOSITION_TEXT)
                    CHECK(text.find(deposition_text) == std::string::npos);
                const bool refined = std::string(file).starts_with("_refined");
                for (const char *remark : {"2001-02-03", "03-FEB-01", "Depositor", "DEPOSITOR", "TETRAMERIC", "REMARK 280", "REMARK 290", "REMARK 350",
                                           "REMARK 465", "REMARK 500", "REMARK 800", "AUTHOR"})
                    CHECK(text.find(remark) == std::string::npos);
                // of the experiment, the method of the run's alone
                for (const char *category : {"_reflns.", "_diffrn", "_exptl_crystal", "_exptl.crystals_number",
                                             "_audit_author.", "_pdbx_database_status.", "_pdbx_struct_assembly",
                                             "_cell.Z_PDB"})
                    CHECK(text.find(category) == std::string::npos);
                // a placed model has no refinement of rugnux's to state; a refined one states that, and only that
                const bool cif = std::string(file).ends_with(".cif");
                for (const char *statistic : {"_refine.ls_R_factor_R_free", "_refine.ls_number_reflns_R_free"})
                    CHECK((text.find(statistic) != std::string::npos) == (refined && cif));
                for (const char *statistic : {"REMARK   2 RESOLUTION.", "FREE R VALUE", "PROGRAM"})
                    CHECK((text.find(statistic) != std::string::npos) == (refined && !cif));

                // the molecule, its classification and its TLS groups are there
                const gemmi::Structure back = gemmi::read_structure_gz(prefix + file);
                CHECK(gemmi::count_atom_sites(back) == gemmi::count_atom_sites(model));
                CHECK(back.get_info("_struct_keywords.pdbx_keywords") == "TEST PROTEIN");
                REQUIRE(back.meta.get_tls_groups() != nullptr);
                REQUIRE(back.meta.get_tls_groups()->size() == 1);
                CHECK(back.meta.get_tls_groups()->front().T.u22 == Catch::Approx(0.12));
                REQUIRE(back.meta.refinement.size() == 1);
                const gemmi::RefinementInfo &r = back.meta.refinement[0];
                if (refined) {
                    CHECK(back.resolution == 1.8);
                    CHECK(r.resolution_high == 1.8);
                    CHECK(r.resolution_low == 30.0);
                    CHECK(r.reflection_count == 2000);
                    CHECK(r.rfree_set_count == 100);
                    CHECK(r.r_work == 0.2345);
                    CHECK(r.r_free == 0.2789);
                } else {
                    // no free-set count for a later --mode refine to take for the count of this file's free set
                    CHECK(back.resolution == 0);
                    CHECK(r.rfree_set_count == -1);
                    CHECK(std::isnan(r.r_work));
                    CHECK(std::isnan(r.r_free));
                }
                for (const gemmi::SoftwareItem &program : back.meta.software)
                    CHECK((program.name == "Rugnux" || program.name == "Jungfraujoch"));
                CHECK(std::any_of(back.meta.software.begin(), back.meta.software.end(), [](const auto &program) {
                    return program.classification == gemmi::SoftwareItem::Refinement;
                }) == refined);
                CHECK(back.get_info("_entry.id") == (std::string(file).ends_with(".cif") ? "model" : ""));
            }
        // jfjoch_writer's files are rugnux's, with Jungfraujoch named for the data collection
        const gemmi::Structure written = gemmi::read_structure_gz(live + "_refined_model.cif");
        REQUIRE(written.meta.software.size() == 5);
        CHECK(written.meta.software[3].classification == gemmi::SoftwareItem::Refinement);
        CHECK(written.meta.software[4].name == "Jungfraujoch");
        for (const char *file : {"_model.pdb", "_refined_model.pdb"})
            CHECK(ReadFile(live + file) == ReadFile(offline + file));
    }

    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: a model file states the experiment's method, a placement by molecular replacement and "
          "the twin domains of its refinement", "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_record";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const gemmi::SpaceGroup &sg = *gemmi::find_spacegroup_by_name("P 43");
    // an X-ray entry, with TLS groups: what it says of its experiment is not what the run's is
    const gemmi::Structure model = DepositedModel();

    struct Run {
        const char *name;
        bool electrons, by_mr;
        const char *twin_law;                  // as RefinementResult::twin_law; empty: not twinned
        std::vector<double> twin_fractions;
        std::vector<std::pair<std::string, std::string>> pdb_domains;   // TWIN OPERATOR, TWIN FRACTION
    };
    const Run runs[] = {
        {"xray_mr", false, true, "", {}, {}},
        {"xray_as_given", false, false, "", {}, {}},
        {"electron_as_given_twinned", true, false, "k,h,-l", {0.25}, {{"H,K,L", "0.750"}, {"K,H,-L", "0.250"}}},
        {"xray_mr_three_domains", false, true, "k,h,-l;-h,-k,l", {0.25, 0.125},
         {{"H,K,L", "0.625"}, {"K,H,-L", "0.250"}, {"-H,-K,L", "0.125"}}},
    };
    for (const Run &run : runs) {
        RefinementResult rf = TestRefinement();
        rf.twinned = *run.twin_law != 0;
        rf.twin_law = run.twin_law;
        rf.twin_domain_fractions = run.twin_fractions;
        // the record names the table the process computes with
        UseElectronFormFactors(run.electrons);
        const ModelRecord placed_record = RugnuxModelRecord(run.electrons, run.by_mr);
        const ModelRecord refined_record = RugnuxModelRecord(placed_record, rf);
        UseElectronFormFactors(false);
        const std::string method = run.electrons ? "ELECTRON CRYSTALLOGRAPHY" : "X-RAY DIFFRACTION";

        // as rugnux writes them, and as jfjoch_writer does from the END block
        const std::string offline = (dir / (std::string(run.name) + "_rugnux")).string();
        const std::string live = (dir / (std::string(run.name) + "_writer")).string();
        WritePlacedModel(model, TEST_CELL, sg, offline, logger, placed_record);
        WritePlacedModel(model, TEST_CELL, sg, offline + "_refined", logger, refined_record);
        EndMessage end{};
        end.placed_model = PlacedModelFromStructure(model, TEST_CELL, sg.xhm(), placed_record);
        end.refined_model = PlacedModelFromStructure(model, TEST_CELL, sg.xhm(), refined_record);
        std::vector<uint8_t> buffer(MESSAGE_SIZE_FOR_START_END);
        CBORStream2Serializer serializer(buffer.data(), buffer.size());
        REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
        auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
        REQUIRE(deserialized);
        REQUIRE(deserialized->end_message);
        WriteRugnuxResultFiles(*deserialized->end_message, live, false, logger);

        for (const std::string &prefix : {offline, live})
            for (const char *file : {"_model.cif", "_model.pdb", "_refined_model.cif", "_refined_model.pdb"}) {
                INFO(prefix << file);
                const bool refined = std::string(file).starts_with("_refined");
                const bool cif = std::string(file).ends_with(".cif");
                const std::string text = ReadFile(prefix + file);
                REQUIRE(!text.empty());
                gemmi::Structure back = gemmi::read_structure_gz(prefix + file);

                // the method: _exptl.method / EXPDTA, and the refinement under it
                CHECK(back.get_info("_exptl.method") == method);
                if (!cif)
                    CHECK(text.find("EXPDTA    " + method) != std::string::npos);
                // (a placed model's is there for its TLS groups alone)
                if (cif) {
                    REQUIRE(back.meta.refinement.size() == 1);
                    CHECK(back.meta.refinement[0].id == method);
                    // the table the atoms scattered with: the electron one on electron data
                    CHECK(text.find("_atom_type.scat_source") != std::string::npos);
                    CHECK((text.find("Table 4.3.2.2 (electrons") != std::string::npos) == run.electrons);
                    CHECK((text.find("Table 6.1.1.4") != std::string::npos) == !run.electrons);
                }
                CHECK(text.find("_reflns.") == std::string::npos);

                // the phasing is rugnux's only where molecular replacement placed the model
                if (cif) {
                    const auto has = [&](gemmi::SoftwareItem::Classification role) {
                        return std::any_of(back.meta.software.begin(), back.meta.software.end(),
                                           [&](const auto &program) {
                            return program.name == "Rugnux" && program.classification == role;
                        });
                    };
                    CHECK(has(gemmi::SoftwareItem::DataReduction));
                    CHECK(has(gemmi::SoftwareItem::DataScaling));
                    CHECK(has(gemmi::SoftwareItem::Phasing) == run.by_mr);
                    CHECK(has(gemmi::SoftwareItem::Refinement) == refined);
                }

                // the twin domains, and what they make of the R factors: in the refined model of a twinned refinement
                const bool twinned = refined && !run.pdb_domains.empty();
                for (const char *twin_text : {"_pdbx_reflns_twin", "_refine.details", "TWIN DETAILS", "TWIN OPERATOR",
                                              "OTHER REFINEMENT REMARKS", "twin R factors", "TWIN R FACTORS"})
                    if (!twinned)
                        CHECK(text.find(twin_text) == std::string::npos);
                if (twinned && cif) {
                    gemmi::cif::Document doc = gemmi::cif::read_string(text);
                    gemmi::cif::Table domains = doc.blocks[0].find("_pdbx_reflns_twin.",
                                                                   {"domain_id", "operator", "fraction"});
                    REQUIRE(domains.length() == run.pdb_domains.size());
                    for (size_t d = 0; d < run.pdb_domains.size(); d++) {
                        CHECK(domains[d].str(0) == std::to_string(d + 1));
                        CHECK(gemmi::to_upper(domains[d].str(1)) == run.pdb_domains[d].first);
                        CHECK(domains[d].str(2) == run.pdb_domains[d].second);
                    }
                    const std::string *details = doc.blocks[0].find_value("_refine.details");
                    REQUIRE(details != nullptr);
                    CHECK(details->find("twin R factors") != std::string::npos);
                    // and the statistics beside it still read
                    CHECK(back.meta.refinement[0].r_free == 0.2789);
                }
                if (twinned && !cif) {
                    CHECK(text.find(fmt::format("REMARK   3   NUMBER OF TWIN DOMAINS  : {}", run.pdb_domains.size()))
                          != std::string::npos);
                    for (size_t d = 0; d < run.pdb_domains.size(); d++)
                        CHECK(text.find(fmt::format("{:<80}\n{:<80}\n{:<80}\n",
                                                    fmt::format("REMARK   3      TWIN DOMAIN   : {}", d + 1),
                                                    "REMARK   3      TWIN OPERATOR : " + run.pdb_domains[d].first,
                                                    "REMARK   3      TWIN FRACTION : " + run.pdb_domains[d].second))
                              != std::string::npos);
                    CHECK(text.find("REMARK   3  OTHER REFINEMENT REMARKS: REFINED AGAINST THE DATA AS TWINNED:")
                          != std::string::npos);
                    CHECK(text.find("TWIN R FACTORS") != std::string::npos);
                    CHECK(back.meta.refinement[0].r_free == 0.2789);
                    std::istringstream lines(text);
                    for (std::string line; std::getline(lines, line);)
                        CHECK(line.size() <= 80);
                }
            }
        // jfjoch_writer's files are rugnux's, with Jungfraujoch named for the data collection
        CHECK(ReadFile(live + "_refined_model.cif")
              == PlacedModelMmcif(model, TEST_CELL, sg, WithJungfraujoch(refined_record)));
        for (const char *file : {"_model.pdb", "_refined_model.pdb"})
            CHECK(ReadFile(live + file) == ReadFile(offline + file));
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: the refinement's model, maps and blobs reach the writer through the END block",
          "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_refined";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string original = (dir / "rugnux").string();
    const std::string written = (dir / "writer").string();
    const gemmi::SpaceGroup &sg = *gemmi::find_spacegroup_by_name("P 43 21 2");

    // As rugnux writes them (RugnuxOutputFiles.cpp): WritePlacedModel at <prefix>_refined, the maps' MTZ, and
    // the blobs' JSON.
    const RefinementResult rf = TestRefinement();
    WritePlacedModel(TestModel(), TEST_CELL, sg, original + "_refined", logger,
                     WithJungfraujoch(RugnuxModelRecord(RugnuxModelRecord(false, true), rf)));
    MtzTable maps;
    maps.unit_cell = TEST_CELL;
    maps.space_group_name = sg.xhm();
    maps.datasets = {{"HKL_base", "HKL_base", "HKL_base", 0.0f}, {"refined", "refined", "refined", 1.0f}};
    for (const auto &[label, type] : std::vector<std::pair<const char *, char>>{
             {"H", 'H'}, {"K", 'H'}, {"L", 'H'}, {"FWT", 'F'}, {"PHWT", 'P'}, {"DELFWT", 'F'}, {"PHDELWT", 'P'}})
        maps.columns.push_back({label, type, type == 'H' ? 0 : 1, {}});
    for (int i = 1; i <= 30; i++) {
        const float row[] = {static_cast<float>(i % 5), static_cast<float>(i % 7), static_cast<float>(i),
                             10.0f + i, static_cast<float>((i * 37) % 360), 0.5f * i, static_cast<float>(i)};
        for (size_t c = 0; c < maps.columns.size(); c++)
            maps.columns[c].values.push_back(row[c]);
    }
    WriteMtz(WithJungfraujoch(maps), original + "_refined_maps.mtz");
    std::vector<DensityBlob> blobs(2);
    blobs[0] = {.kind = DensityBlob::Kind::Ligand, .centroid = {12.25, -3.5, 40.125}, .peak_sigma = 7.3,
                .volume = 41.2, .score = 160.4, .nearest_atom_distance = 3.1, .nearest_atom = "OG1 THR A42",
                .polar_contacts = 2, .metal_contacts = 0, .anomalous_sigma = 0.0};
    blobs[1] = {.kind = DensityBlob::Kind::Water, .centroid = {1.0 / 3.0, 2.0, 3.0}, .peak_sigma = 4.4,
                .volume = 2.5, .score = 9.1, .nearest_atom_distance = 2.8, .nearest_atom = "O HOH A101",
                .polar_contacts = 3, .metal_contacts = 1, .anomalous_sigma = 1.25};
    { std::ofstream f(original + "_blobs.json"); f << DensityBlobsJson(DensityBlobsToMessage(blobs)); }

    // As the broker puts them in the END message (JFJochReceiverRugnuxRotation::AddToEndMessage).
    EndMessage end{};
    end.refined_model = PlacedModelFromStructure(TestModel(), TEST_CELL, sg.xhm(), RugnuxModelRecord(RugnuxModelRecord(false, true), rf));
    end.refined_map_coefficients = maps;
    end.blobs = DensityBlobsToMessage(blobs);
    std::vector<uint8_t> buffer(16 * 1024 * 1024);
    CBORStream2Serializer serializer(buffer.data(), buffer.size());
    REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
    auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
    REQUIRE(deserialized);
    REQUIRE(deserialized->end_message);
    const EndMessage &out = *deserialized->end_message;
    REQUIRE(out.refined_model);
    REQUIRE(out.refined_map_coefficients);
    REQUIRE(out.blobs);
    CHECK(!out.placed_model);
    CHECK(out.refined_model->x == end.refined_model->x);
    CHECK(out.blobs->kind == std::vector<std::string>{"LIGAND", "WATER"});
    CHECK(out.blobs->x == end.blobs->x);
    CHECK(out.blobs->nearest_atom == end.blobs->nearest_atom);
    CHECK(out.blobs->metal_contacts == end.blobs->metal_contacts);
    CHECK(out.blobs->anomalous_sigma == end.blobs->anomalous_sigma);

    WriteRugnuxResultFiles(out, written, false, logger);
    CHECK(ReadFile(written + "_refined_model.cif") == ReadFile(original + "_refined_model.cif"));
    CHECK(ReadFile(written + "_refined_model.pdb") == ReadFile(original + "_refined_model.pdb"));
    CHECK(ReadFile(written + "_refined_maps.mtz") == ReadFile(original + "_refined_maps.mtz"));
    CHECK(ReadFile(written + "_blobs.json") == ReadFile(original + "_blobs.json"));
    CHECK(!std::filesystem::exists(written + "_model.cif"));
    CHECK(!std::filesystem::exists(written + "_blobs.json.tmp"));
    const auto json = nlohmann::json::parse(ReadFile(written + "_blobs.json"));
    REQUIRE(json["blobs"].size() == 2);
    CHECK(json["blobs"][0]["kind"] == "LIGAND");
    CHECK(json["blobs"][1]["centroid"][0].get<double>() == 1.0 / 3.0);

    // A blobs block whose fields disagree is reported, not written.
    DensityBlobsMessage bad = *end.blobs;
    bad.score.pop_back();
    CHECK_THROWS(DensityBlobsJson(bad));
    EndMessage bad_end{};
    bad_end.blobs = bad;
    REQUIRE_NOTHROW(WriteRugnuxResultFiles(bad_end, written + "_bad", false, logger));
    CHECK(!std::filesystem::exists(written + "_bad_blobs.json"));

    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: the results report reaches the writer through the END block as rugnux writes it",
          "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_report";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string original = (dir / "rugnux").string();
    const std::string written = (dir / "writer").string();

    DiffractionExperiment x(DetJF(1));
    x.ImagesPerTrigger(600);
    ProcessResult result;
    result.images_processed = 600;
    result.consensus_cell = TEST_CELL;
    result.space_group = *gemmi::find_spacegroup_by_name("P 43 21 2");

    // As rugnux writes it (WriteResultReport), and as the broker puts it in the END message
    // (JFJochReceiverRugnuxRotation): the text of the same document
    const ReportDocument doc = WriteResultReport(original, "in.h5", x, result, logger);
    EndMessage end{};
    end.report = RenderReportText(doc, false);
    std::vector<uint8_t> buffer(16 * 1024 * 1024);
    CBORStream2Serializer serializer(buffer.data(), buffer.size());
    REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
    auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
    REQUIRE(deserialized);
    REQUIRE(deserialized->end_message);
    REQUIRE(deserialized->end_message->report);
    WriteRugnuxResultFiles(*deserialized->end_message, written, false, logger);
    CHECK(ReadFile(written + "_report.txt") == ReadFile(original + "_report.txt"));
    CHECK(!std::filesystem::exists(written + "_report.txt.tmp"));
    CHECK(!std::filesystem::exists(written + ".mtz"));

    // A report is tens of kB, longer than a string of the stream used to be read back
    end.report = std::string(100000, 'r') + "\n";
    CBORStream2Serializer long_serializer(buffer.data(), buffer.size());
    REQUIRE_NOTHROW(long_serializer.SerializeSequenceEnd(end));
    deserialized = CBORStream2Deserialize(buffer.data(), long_serializer.GetBufferSize());
    REQUIRE(deserialized->end_message->report);
    CHECK(*deserialized->end_message->report == *end.report);

    // No report, no file
    EndMessage none{};
    WriteRugnuxResultFiles(none, written + "_none", false, logger);
    CHECK(!std::filesystem::exists(written + "_none_report.txt"));

    std::filesystem::remove_all(dir);
}

TEST_CASE("RugnuxResultFiles: a large model, large map coefficients and a long report reach the writer through the "
          "END block", "[rugnux_result_files]") {
    Logger logger("RugnuxResultFiles");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "rugnux_result_files_large";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string original = (dir / "rugnux").string();
    const std::string written = (dir / "writer").string();
    const gemmi::SpaceGroup &p1 = *gemmi::find_spacegroup_by_name("P 1");

    // 40 chains of 6000 residues, each chain its own entity with its full sequence: 2.4 10^5 atoms and a metadata
    // block of megabytes, far past the 16 kB the CBOR string decoder once allowed.
    gemmi::Structure st;
    st.name = "large";
    st.cell = gemmi::UnitCell(300, 300, 300, 90, 90, 90);
    st.spacegroup_hm = "P 1";
    gemmi::Model &m = st.models.emplace_back(1);
    for (int c = 0; c < 40; c++) {
        const std::string chain(1, static_cast<char>(c < 26 ? 'A' + c : 'a' + c - 26));
        gemmi::Entity &e = st.entities.emplace_back(std::to_string(c + 1));
        e.entity_type = gemmi::EntityType::Polymer;
        e.polymer_type = gemmi::PolymerType::PeptideL;
        e.subchains = {chain};
        gemmi::Chain &ch = m.chains.emplace_back(chain);
        for (int r = 1; r <= 6000; r++) {
            // The first six residues spell the chain number, so that no two entities are the same
            const char *name = (r <= 6) ? (((c >> (r - 1)) & 1) ? "TRP" : "GLY")
                                        : (r % 3 == 0) ? "ALA" : (r % 3 == 1) ? "GLY" : "SER";
            e.full_sequence.emplace_back(name);
            gemmi::Residue &res = ch.residues.emplace_back(gemmi::ResidueId{gemmi::SeqId(r, ' '), {}, name});
            res.het_flag = 'A';
            res.subchain = chain;
            res.entity_id = e.name;
            res.label_seq = r;
            gemmi::Atom &a = res.atoms.emplace_back();
            a.name = "CA";
            a.element = gemmi::Element("C");
            a.pos = gemmi::Position(0.1 * r, 3.0 * c, 0.01 * r * c);
            a.b_iso = 20.0f + static_cast<float>(r % 17);
            a.occ = 1.0f;
        }
    }
    st.setup_cell_images();

    const UnitCell cell{300.0f, 300.0f, 300.0f, 90.0f, 90.0f, 90.0f};
    WritePlacedModel(st, cell, p1, original, logger, WithJungfraujoch(RugnuxModelRecord(false, true)));

    MtzTable maps;
    maps.unit_cell = cell;
    maps.space_group_name = p1.xhm();
    maps.datasets = {{"HKL_base", "HKL_base", "HKL_base", 0.0f}, {"m", "m", "m", 1.0f}};
    for (const auto &[label, type] : std::vector<std::pair<const char *, char>>{
             {"H", 'H'}, {"K", 'H'}, {"L", 'H'}, {"FWT", 'F'}, {"PHWT", 'P'}, {"DELFWT", 'F'}, {"PHDELWT", 'P'}})
        maps.columns.push_back({label, type, type == 'H' ? 0 : 1, {}});
    for (int i = 0; i < 1000000; i++) {
        const float row[] = {static_cast<float>(i % 100), static_cast<float>((i / 100) % 100),
                             static_cast<float>(i / 10000), 10.0f + static_cast<float>(i % 1000),
                             static_cast<float>((i * 37) % 360), 0.5f, static_cast<float>(i % 360)};
        for (size_t c = 0; c < maps.columns.size(); c++)
            maps.columns[c].values.push_back(row[c]);
    }
    WriteMtz(WithJungfraujoch(maps), original + "_maps.mtz");

    std::string report;
    for (int i = 0; i < 20000; i++)
        report += "Line " + std::to_string(i) + " of a long results report\n";

    EndMessage end{};
    end.placed_model = PlacedModelFromStructure(st, cell, p1.xhm(), RugnuxModelRecord(false, true));
    end.map_coefficients = maps;
    end.report = report;
    REQUIRE(end.placed_model->metadata_mmcif.size() > 3 * 1024 * 1024);

    std::vector<uint8_t> buffer(MESSAGE_SIZE_FOR_START_END);
    CBORStream2Serializer serializer(buffer.data(), buffer.size());
    REQUIRE_NOTHROW(serializer.SerializeSequenceEnd(end));
    std::cout << "END message with " << end.placed_model->x.size() << " atoms, a metadata block of "
              << end.placed_model->metadata_mmcif.size() << " bytes, " << maps.columns[0].values.size()
              << " map coefficients and a report of " << report.size() << " bytes: " << serializer.GetBufferSize()
              << " bytes" << std::endl;
    auto deserialized = CBORStream2Deserialize(buffer.data(), serializer.GetBufferSize());
    REQUIRE(deserialized);
    REQUIRE(deserialized->end_message);
    const EndMessage &out = *deserialized->end_message;
    REQUIRE(out.placed_model);
    REQUIRE(out.map_coefficients);
    CHECK(out.placed_model->metadata_mmcif == end.placed_model->metadata_mmcif);
    CHECK(out.placed_model->x == end.placed_model->x);
    CHECK(out.placed_model->chain == end.placed_model->chain);
    CHECK(out.map_coefficients->columns[6].values == maps.columns[6].values);
    CHECK(out.report == report);

    WriteRugnuxResultFiles(out, written, false, logger);
    CHECK(ReadFile(written + "_maps.mtz") == ReadFile(original + "_maps.mtz"));
    CHECK(ReadFile(written + "_report.txt") == report);
    const gemmi::Structure back = gemmi::read_structure_gz(written + "_model.cif");
    CHECK(gemmi::count_atom_sites(back) == gemmi::count_atom_sites(st));
    REQUIRE(back.entities.size() == 40);
    CHECK(back.entities[39].full_sequence.size() == 6000);

    std::filesystem::remove_all(dir);

}

TEST_CASE("RugnuxResultFiles: a long text sent uncompressed is still read", "[rugnux_result_files]") {
    // As a producer from before the texts were gzipped sends the report: a plain CBOR text string
    std::string report;
    for (int i = 0; i < 5000; i++)
        report += "Line " + std::to_string(i) + " of a results report\n";
    std::vector<uint8_t> buffer(2 * report.size() + 1024);
    CborEncoder encoder, map_encoder;
    cbor_encoder_init(&encoder, buffer.data(), buffer.size(), 0);
    REQUIRE(cbor_encode_tag(&encoder, CborSignatureTag) == CborNoError);
    REQUIRE(cbor_encoder_create_map(&encoder, &map_encoder, CborIndefiniteLength) == CborNoError);
    REQUIRE(cbor_encode_text_stringz(&map_encoder, "type") == CborNoError);
    REQUIRE(cbor_encode_text_stringz(&map_encoder, "end") == CborNoError);
    REQUIRE(cbor_encode_text_stringz(&map_encoder, "report") == CborNoError);
    REQUIRE(cbor_encode_text_string(&map_encoder, report.data(), report.size()) == CborNoError);
    REQUIRE(cbor_encoder_close_container(&encoder, &map_encoder) == CborNoError);

    auto deserialized = CBORStream2Deserialize(buffer.data(), cbor_encoder_get_buffer_size(&encoder, buffer.data()));
    REQUIRE(deserialized);
    REQUIRE(deserialized->end_message);
    CHECK(deserialized->end_message->report == report);
}
