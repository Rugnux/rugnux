// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// The synthetic models the CPU and the GPU cases of model validation share.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <utility>

#include <gemmi/mmread_gz.hpp>
#include <gemmi/fourier.hpp>
#include <gemmi/solmask.hpp>

#include "../common/Logger.h"
#include "../image_analysis/structure_refinement/ModelFFT.h"
#include "../image_analysis/structure_refinement/ModelGrid.h"
#include "../image_analysis/structure_refinement/ModelValidation.h"
#include "../image_analysis/structure_refinement/RigidBodyRefine.h"
#include "../image_analysis/structure_refinement/SigmaA.h"
#include "../writer/WriteModel.h"
#include "../writer/RugnuxModelFile.h"
#include "../image_analysis/scale_merge/ReindexAmbiguity.h"
#include "../rugnux/ModelStep.h"
#include "../rugnux/ModelStage.h"
#include "../image_analysis/scale_merge/CrystalSetting.h"

namespace {
    // A synthetic P1 cell with two carbon atoms - enough for a reader to produce a Structure with
    // atoms, a cell and a space group, which is all these tests are about. Neutral by construction:
    // no real specimen's parameters are involved.
    const char *kMmcif = R"(data_test
_cell.length_a      40.000
_cell.length_b      50.000
_cell.length_c      60.000
_cell.angle_alpha   90.000
_cell.angle_beta    90.000
_cell.angle_gamma   90.000
_symmetry.space_group_name_H-M   'P 1'
loop_
_atom_site.group_PDB
_atom_site.id
_atom_site.type_symbol
_atom_site.label_alt_id
_atom_site.label_atom_id
_atom_site.label_comp_id
_atom_site.label_asym_id
_atom_site.label_seq_id
_atom_site.Cartn_x
_atom_site.Cartn_y
_atom_site.Cartn_z
_atom_site.occupancy
_atom_site.B_iso_or_equiv
ATOM 1 C . CA GLY A 1 10.000 12.000 14.000 1.00 20.00
ATOM 2 C . CB GLY A 1 12.000 14.000 16.000 1.00 20.00
)";

    const char *kPdb =
        "CRYST1   40.000   50.000   60.000  90.00  90.00  90.00 P 1           1\n"
        "ATOM      1  CA  GLY A   1      10.000  12.000  14.000  1.00 20.00           C\n"
        "ATOM      2  CB  GLY A   1      12.000  14.000  16.000  1.00 20.00           C\n"
        "END\n";

    // A synthetic "protein": carbons filling one asymmetric unit of a small cell. The space group
    // matters - in P1 the origin is free in all three directions, so |F| does not change when the
    // whole content is translated and there is no translation to recover. No specimen is involved;
    // the positions come out of a fixed seed.
    const char *kCryst      = "CRYST1   30.000   34.000   38.000  90.00  90.00  90.00 P 21 21 21    4\n";
    // The same cell in a polar group: b is the unique axis, so the origin is free along y alone.
    const char *kPolarCryst = "CRYST1   30.000   34.000   38.000  90.00  90.00  90.00 P 1 2 1       2\n";

    std::string ClusterPdb(const char *cryst = kCryst, unsigned seed = 20260902) {
        std::string pdb = cryst;
        std::mt19937 rng(seed);
        std::uniform_real_distribution<double> x(2, 14), y(2, 16), z(2, 18);
        char line[96];
        for (int i = 1; i <= 150; i++) {
            std::snprintf(line, sizeof line,
                          "ATOM  %5d  C   UNK A   1    %8.3f%8.3f%8.3f  1.00 20.00           C\n",
                          i, x(rng), y(rng), z(rng));
            pdb += line;
        }
        return pdb + "END\n";
    }

    // The same two atoms as kPdb, plus an anisotropic U, a partial occupancy and a water: a written
    // model has to carry what the input carried, not only its coordinates.
    const char *kPdbRich =
        "CRYST1   40.000   50.000   60.000  90.00  90.00  90.00 P 1           1\n"
        "ATOM      1  CA  GLY A   1      10.000  12.000  14.000  1.00 20.00           C\n"
        "ANISOU    1  CA  GLY A   1     1000   1200   1400    100    200    300       C\n"
        "ATOM      2  CB  GLY A   1      12.000  14.000  16.000  0.60 25.00           C\n"
        "HETATM    3  O   HOH A 101      20.000  22.000  24.000  1.00 30.00           O\n"
        "END\n";

    std::string WriteTemp(const std::string &name, const char *content) {
        std::ofstream f(name);
        f << content;
        f.close();
        return name;
    }

    RugnuxModel ReadModel(const std::string &path) {
        return ReadRugnuxModelFile(path);
    }

    // A model's own intensities as data merged in `data_sg`, a subgroup of its group, on the axes `basis` carries
    // coordinates from to the model's. One reflection in twenty is free.
    std::vector<MergedReflection> IntensitiesInSubgroup(const RugnuxModel &model, const gemmi::Op &basis,
                                                        const gemmi::SpaceGroup &data_sg, double d_min, Logger &logger) {
        const gemmi::GroupOps gops = model.structure.find_spacegroup()->operations(), data_gops = data_sg.operations();
        const gemmi::ReciprocalAsu asu(&data_sg);
        std::map<gemmi::Miller, MergedReflection> unique;
        for (const MergedReflection &r : ModelReferenceIntensities(model, {}, {}, d_min, logger))
            for (const gemmi::Op &op : gops.sym_ops) {
                const gemmi::Miller h = op.apply_to_hkl({{r.h, r.k, r.l}});
                const gemmi::Miller p = asu.to_asu(basis.apply_to_hkl(h), data_gops).first;
                MergedReflection m = r;
                m.h = p[0];
                m.k = p[1];
                m.l = p[2];
                m.F = std::sqrt(std::max(0.0f, r.I));
                unique[p] = m;
            }
        std::vector<MergedReflection> obs;
        for (const auto &[h, r] : unique) {
            obs.push_back(r);
            obs.back().rfree_flag = obs.size() % 20 == 0;
        }
        return obs;
    }
}

namespace {
    // The five groups of ModelValidation_ParallelGriddingMatchesGemmi: none, a centring, screws, a
    // cubic body centring and a cubic face centring with a diamond glide.
    const char *kRigidBodyCrysts[] = {
        "CRYST1   40.000   50.000   60.000  90.00  90.00  90.00 P 1           1\n",
        "CRYST1   40.000   50.000   60.000  90.00 100.00  90.00 C 1 2 1       4\n",
        "CRYST1   40.000   50.000   60.000  90.00  90.00  90.00 P 21 21 21    4\n",
        "CRYST1   60.000   60.000   60.000  90.00  90.00  90.00 I 2 3        24\n",
        "CRYST1   80.000   80.000   80.000  90.00  90.00  90.00 F 41 3 2     96\n",
    };

    // ClusterPdb() in `cryst`, every third atom anisotropic.
    gemmi::Structure AnisoCluster(const char *cryst) {
        const auto path = WriteTemp("rigid_body_composition_test.pdb", ClusterPdb(cryst).c_str());
        gemmi::Structure st = gemmi::read_structure_gz(path, gemmi::CoorFormat::Detect);
        std::filesystem::remove(path);
        st.setup_cell_images();
        int i = 0;
        for (gemmi::Chain &ch : st.models[0].chains)
            for (gemmi::Residue &r : ch.residues)
                for (gemmi::Atom &a : r.atoms)
                    if (i++ % 3 == 0)
                        a.aniso = {0.30f, 0.25f, 0.20f, 0.02f, -0.01f, 0.03f};
        return st;
    }

    // The zone's density calculator, as the rigid body sets it up for `model`.
    gemmi::DensityCalculator<gemmi::IT92<float>, float> ZoneDensity(const gemmi::Structure &st,
                                                                    const gemmi::Model &model, double d_min) {
        gemmi::DensityCalculator<gemmi::IT92<float>, float> dc;
        dc.d_min = d_min;
        dc.rate = 1.5;
        dc.grid.unit_cell = st.cell;
        dc.grid.spacegroup = st.find_spacegroup();
        dc.set_refmac_compatible_blur(model);
        return dc;
    }

    // An engine of the rigid body for `model`, with room for the observations of a zone
    using RigidBodyTargetMaker = std::function<std::unique_ptr<RigidBodyTargetBase>(
        gemmi::Model &model, const gemmi::Structure &st, double zone, size_t observations, Logger &logger)>;

    std::unique_ptr<RigidBodyTargetBase> RigidBodyTargetOnCPU(gemmi::Model &model, const gemmi::Structure &st, double,
                                                              size_t, Logger &) {
        return std::make_unique<RigidBodyTarget>(model, st.cell, *st.find_spacegroup(), 4);
    }

    // The rigid body's Jacobian at q against a central difference of its own residuals - which
    // re-fit the scale at every evaluation - with the bulk-solvent mask held, as the Jacobian holds
    // it. Per column (those in `columns`): the cosine between the two and the ratio of their norms.
    // Also logged, not checked: how far the difference moves once the mask is let move with the body,
    // which is what holding it costs.
    void CheckRigidBodyJacobian(const char *cryst, const double q0[6], const std::vector<int> &columns,
                                double min_cosine, double max_norm_error,
                                const RigidBodyTargetMaker &make_target = RigidBodyTargetOnCPU) {
        Logger logger("CheckRigidBodyJacobian");
        const gemmi::Structure st = AnisoCluster(cryst);
        const gemmi::SpaceGroup *sg = st.find_spacegroup();
        // "Observed" amplitudes: the model's own, as placed at q = 0.
        const auto path = WriteTemp("rigid_body_jacobian_test.pdb", ClusterPdb(cryst).c_str());
        const auto ref = ModelReferenceIntensities(ReadModel(path), {}, {}, 3.0, logger);
        std::filesystem::remove(path);
        REQUIRE_FALSE(ref.empty());

        for (double zone : {6.0, 3.5}) {
            gemmi::AsuData<gemmi::ValueSigma<float>> fobs;
            fobs.unit_cell_ = st.cell;
            fobs.spacegroup_ = sg;
            for (const auto &r : ref)
                if (st.cell.calculate_d({{r.h, r.k, r.l}}) >= zone)
                    fobs.v.push_back({{{r.h, r.k, r.l}}, {std::sqrt(r.I), 1.0f}});
            fobs.ensure_sorted();

            gemmi::Model model = st.models[0];
            const std::unique_ptr<RigidBodyTargetBase> made = make_target(model, st, zone, fobs.v.size(), logger);
            RigidBodyTargetBase &target = *made;
            target.SetZone(fobs, zone);
            const size_t n = target.NumObservations();
            std::vector<double> r(n), jacobian(n * 6);
            REQUIRE(target.Residuals(q0, r.data()));
            REQUIRE(target.Jacobian(q0, jacobian.data()));

            auto difference = [&](int j, double h) {
                double qp[6], qm[6];
                std::copy(q0, q0 + 6, qp);
                std::copy(q0, q0 + 6, qm);
                qp[j] += h;
                qm[j] -= h;
                std::vector<double> rp(n), rm(n), d(n);
                REQUIRE(target.Residuals(qp, rp.data()));
                REQUIRE(target.Residuals(qm, rm.data()));
                for (size_t i = 0; i < n; i++)
                    d[i] = (rp[i] - rm[i]) / (2 * h);
                return d;
            };
            std::vector<std::vector<double>> held(6), moving(6);
            target.hold_mask = true;
            REQUIRE(target.Residuals(q0, r.data()));   // the mask the difference holds is q0's
            for (int j : columns)
                held[j] = difference(j, 0.005);
            // The mask is binary on the grid, so with it moving the difference is taken at the step the
            // Jacobian had when every column moved it (0.01 of the zone's resolution): at 0.005 A it
            // mostly measures which grid points a few atoms happened to cross.
            target.hold_mask = false;
            for (int j : columns)
                moving[j] = difference(j, 0.01 * zone);

            double largest = 0;
            for (int j : columns) {
                double s = 0;
                for (size_t i = 0; i < n; i++)
                    s += gemmi::sq(held[j][i]);
                largest = std::max(largest, std::sqrt(s));
            }
            for (int j : columns) {
                double dot = 0, ours = 0, theirs = 0, dot_moving = 0, norm_moving = 0;
                for (size_t i = 0; i < n; i++) {
                    dot += jacobian[i * 6 + j] * held[j][i];
                    ours += gemmi::sq(jacobian[i * 6 + j]);
                    theirs += gemmi::sq(held[j][i]);
                    dot_moving += moving[j][i] * held[j][i];
                    norm_moving += gemmi::sq(moving[j][i]);
                }
                ours = std::sqrt(ours);
                theirs = std::sqrt(theirs);
                norm_moving = std::sqrt(norm_moving);
                const double cosine = dot / (ours * theirs);
                logger.Info("{} at {:.1f} A, column {}: cosine {:.5f}, norm {:.4f} of the difference's; "
                            "with the mask moving, cosine {:.4f} and norm {:.4f}",
                            std::string(cryst).substr(55, 11), zone, j, cosine, ours / theirs,
                            dot_moving / (norm_moving * theirs), norm_moving / theirs);
                INFO(cryst << " at " << zone << " A, column " << j << ": cosine " << cosine
                           << ", norm ratio " << ours / theirs);
                if (theirs < 1e-3 * largest) {
                    // A direction the origin is free in: |F| does not change, so neither may the column.
                    CHECK(ours < 1e-2 * largest);
                    continue;
                }
                CHECK(cosine >= min_cosine);
                CHECK(std::fabs(ours / theirs - 1) <= max_norm_error);
            }
        }
    }
}
