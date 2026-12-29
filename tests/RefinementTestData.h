// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#pragma once

// The synthetic crystals the CPU and the GPU cases of refinement share.

#include <catch2/catch_all.hpp>
#include <Eigen/Dense>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <vector>

#include <gemmi/it92.hpp>
#include <gemmi/mmread_gz.hpp>
#include <gemmi/neighbor.hpp>
#include <gemmi/modify.hpp>
#include <gemmi/sfcalc.hpp>
#include <gemmi/symmetry.hpp>
#include <spdlog/fmt/fmt.h>

#include "../common/CUDAWrapper.h"
#include "../common/HostMemory.h"
#include "../common/Logger.h"
#include "../common/UnitCell.h"
#include "../image_analysis/scale_merge/RfreeFlags.h"
#include "../image_analysis/structure_refinement/ClashRelief.h"
#include "../image_analysis/structure_refinement/ModelGrid.h"
#include "../image_analysis/structure_refinement/MonomerLibrary.h"
#include "../image_analysis/structure_refinement/PortableRandom.h"
#include "../image_analysis/structure_refinement/Refinement.h"
#include "../image_analysis/structure_refinement/RefinementADP.h"
#include "../image_analysis/structure_refinement/RefinementMath.h"
#include "../image_analysis/structure_refinement/RefinementMinimiser.h"
#include "../image_analysis/structure_refinement/RefinementNcs.h"
#include "../image_analysis/structure_refinement/RefinementRestraints.h"
#include "../image_analysis/structure_refinement/RefinementXray.h"

namespace {

// Copies of residue `code` at the embedded dictionary's ideal coordinates (hydrogens left out), each turned and
// moved to a place of its own in the cell.
gemmi::Structure residue_crystal(const std::vector<std::string> &codes, const gemmi::UnitCell &cell, const char *group,
                                 unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> frac(0.0, 1.0), angle(-3.1, 3.1);
    gemmi::Structure st;
    st.cell = cell;
    st.spacegroup_hm = group;
    st.setup_cell_images();
    gemmi::Model model(1);
    gemmi::Chain chain("A");
    int seq = 1;
    for (const std::string &code : codes) {
        const gemmi::ChemComp &cc = EmbeddedMonomerLibrary().monomers.at(code);
        gemmi::Residue res;
        res.name = code;
        res.seqid = gemmi::SeqId(seq++, ' ');
        res.het_flag = 'H';
        res.entity_type = gemmi::EntityType::NonPolymer;
        const gemmi::Position centre = cell.orthogonalize(gemmi::Fractional(frac(rng), frac(rng), frac(rng)));
        const double ax = angle(rng), ay = angle(rng), az = angle(rng);
        const gemmi::Mat33 rot = gemmi::Mat33(1, 0, 0, 0, std::cos(ax), -std::sin(ax), 0, std::sin(ax), std::cos(ax))
                                     .multiply(gemmi::Mat33(std::cos(ay), 0, std::sin(ay), 0, 1, 0, -std::sin(ay), 0, std::cos(ay)))
                                     .multiply(gemmi::Mat33(std::cos(az), -std::sin(az), 0, std::sin(az), std::cos(az), 0, 0, 0, 1));
        for (const gemmi::ChemComp::Atom &ca : cc.atoms) {
            if (ca.is_hydrogen())
                continue;
            gemmi::Atom a;
            a.name = ca.id;
            a.element = ca.el;
            a.pos = gemmi::Position(rot.multiply(ca.xyz)) + centre;
            a.b_iso = 20.0f;
            a.occ = 1.0f;
            res.atoms.push_back(a);
        }
        chain.residues.push_back(res);
    }
    model.chains.push_back(chain);
    st.models.push_back(model);
    return st;
}

// Atoms of a few elements scattered over the cell.
gemmi::Structure random_crystal(const gemmi::UnitCell &cell, const char *group, int n, unsigned seed) {
    std::mt19937 rng(seed);
    const gemmi::El elements[] = {gemmi::El::C, gemmi::El::N, gemmi::El::O, gemmi::El::S};
    gemmi::Structure st;
    st.cell = cell;
    st.spacegroup_hm = group;
    st.setup_cell_images();
    gemmi::Model model(1);
    gemmi::Chain chain("A");
    gemmi::Residue res;
    res.name = "UNK";
    res.seqid = gemmi::SeqId(1, ' ');
    for (int i = 0; i < n; i++) {
        gemmi::Atom a;
        a.name = "X";
        a.element = elements[i % 4];
        // drawn one by one: the order of a call's arguments is not fixed across compilers
        const double x = PortableUniform(rng), y = PortableUniform(rng), z = PortableUniform(rng);
        a.pos = cell.orthogonalize(gemmi::Fractional(x, y, z));
        a.b_iso = static_cast<float>(PortableUniform(rng, 10.0, 40.0));
        a.occ = 1.0f;
        res.atoms.push_back(a);
    }
    chain.residues.push_back(res);
    model.chains.push_back(chain);
    st.models.push_back(model);
    return st;
}

// Every reflection of the group's ASU to d_min, amplitude 1, one in twenty free.
std::vector<MergedReflection> asu_reflections(const gemmi::UnitCell &cell, const gemmi::SpaceGroup &sg, double d_min) {
    std::vector<MergedReflection> out;
    const gemmi::ReciprocalAsu asu(&sg);
    const gemmi::GroupOps gops = sg.operations();
    const gemmi::Miller lim = cell.get_hkl_limits(d_min);
    int i = 0;
    for (int h = -lim[0]; h <= lim[0]; h++)
        for (int k = -lim[1]; k <= lim[1]; k++)
            for (int l = -lim[2]; l <= lim[2]; l++) {
                const gemmi::Miller m{{h, k, l}};
                if ((h == 0 && k == 0 && l == 0) || !asu.is_in(m) || gops.is_systematically_absent(m))
                    continue;
                const double d = cell.calculate_d(m);
                if (d < d_min)
                    continue;
                MergedReflection r;
                r.h = h;
                r.k = k;
                r.l = l;
                r.d = static_cast<float>(d);
                r.F = 1.0f;
                r.sigmaF = 0.05f;
                r.rfree_flag = (i++ % 20) == 0;
                out.push_back(r);
            }
    return out;
}

// The observations set to |F| of `truth`, and a row model with no scale, no solvent and the likelihood's
// parameters estimated against `model`.
void set_observations(RefinementEngine &engine, RefinementReflections &refl, const gemmi::Model &truth,
                      const gemmi::Model &model) {
    std::vector<std::complex<float>> f;
    engine.Fcalc(truth, f);
    for (size_t m = 0; m < refl.Size(); m++)
        refl.fo[m] = std::abs(f[m]);
    engine.Fcalc(model, f);
    XrayRowModel rows;
    rows.k_total.assign(refl.Size(), 1.0f);
    rows.fmask.assign(refl.Size(), {0, 0});
    EstimateLikelihoodParameters(refl, f, rows);
    engine.SetRowModel(rows);
}

gemmi::Model shaken(const gemmi::Model &model, double sigma, double b_sigma, unsigned seed) {
    std::mt19937 rng(seed);
    gemmi::Model out = model;
    for (gemmi::Chain &ch : out.chains)
        for (gemmi::Residue &r : ch.residues)
            for (gemmi::Atom &a : r.atoms) {
                const double dx = PortableNormal(rng, 0, sigma), dy = PortableNormal(rng, 0, sigma),
                             dz = PortableNormal(rng, 0, sigma);
                a.pos += gemmi::Position(dx, dy, dz);
                a.b_iso = static_cast<float>(std::max(5.0, a.b_iso + PortableNormal(rng, 0, b_sigma)));
            }
    return out;
}

std::vector<gemmi::Atom *> atoms_of(gemmi::Model &model) {
    std::vector<gemmi::Atom *> out;
    for (gemmi::Chain &ch : model.chains)
        for (gemmi::Residue &r : ch.residues)
            for (gemmi::Atom &a : r.atoms)
                out.push_back(&a);
    return out;
}

// The engine's gradient of a few atoms against central differences of its own target.
void check_xray_gradient(RefinementEngine &engine, gemmi::Model model, double tolerance) {
    std::vector<std::array<double, 4>> grad;
    engine.Evaluate(model, &grad);
    std::vector<gemmi::Atom *> atoms = atoms_of(model);
    // The target carries noise of about 1e-8 of its value, which a smaller step turns into scatter of the
    // differences; this step keeps it well inside the tolerance.
    const double hx = 4e-3, hb = 4e-2;
    double max_g = 0;
    for (const auto &g : grad)
        for (int c = 0; c < 4; c++)
            max_g = std::max(max_g, std::fabs(g[c]));
    for (size_t i = 0; i < atoms.size(); i += atoms.size() / 7) {
        for (int c = 0; c < 4; c++) {
            const gemmi::Position p0 = atoms[i]->pos;
            const float b0 = atoms[i]->b_iso;
            const double h = c < 3 ? hx : hb;
            auto set = [&](double s) {
                atoms[i]->pos = p0;
                atoms[i]->b_iso = b0;
                if (c < 3)
                    atoms[i]->pos.at(c) += s;
                else
                    atoms[i]->b_iso = static_cast<float>(b0 + s);
            };
            set(h);
            const double fp = engine.Evaluate(model, nullptr);
            set(-h);
            const double fm = engine.Evaluate(model, nullptr);
            set(0);
            const double fd = (fp - fm) / (2 * h);
            CAPTURE(i, c, fd, grad[i][c], max_g);
            CHECK(std::fabs(fd - grad[i][c]) < tolerance * std::max(std::fabs(fd), 0.05 * max_g));
        }
    }
}

// Every other atom anisotropic, its dev random but traceless, up to a third of its B.
std::vector<AtomAniso> random_aniso(const gemmi::Model &model, unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> d(-1.0, 1.0);
    std::vector<AtomAniso> out;
    int i = 0;
    for (const gemmi::Chain &ch : model.chains)
        for (const gemmi::Residue &r : ch.residues)
            for (const gemmi::Atom &a : r.atoms) {
                AtomAniso an;
                an.on = (i++ % 2) == 0;
                if (an.on) {
                    const double u = a.b_iso / gemmi::u_to_b() / 3.0;
                    double v[6];
                    for (double &x : v)
                        x = u * d(rng);
                    const double t = (v[0] + v[1] + v[2]) / 3.0;
                    an.dev = {static_cast<float>(v[0] - t), static_cast<float>(v[1] - t), static_cast<float>(v[2] - t),
                              static_cast<float>(v[3] / 2), static_cast<float>(v[4] / 2), static_cast<float>(v[5] / 2)};
                }
                out.push_back(an);
            }
    return out;
}

// The engine's U gradient of a few anisotropic atoms against central differences of its own target.
void check_u_gradient(RefinementEngine &engine, const gemmi::Model &model, std::vector<AtomAniso> &aniso,
                      double tolerance) {
    std::vector<std::array<double, 4>> grad;
    engine.SetAniso(&aniso);
    engine.Evaluate(model, &grad);
    const std::vector<std::array<double, 6>> gu = engine.UGradient();
    REQUIRE(gu.size() == aniso.size());
    double max_g = 0;
    for (size_t i = 0; i < gu.size(); i++)
        for (int c = 0; c < 6; c++)
            max_g = std::max(max_g, std::fabs(gu[i][c]));
    const double h = 2e-3;   // A^2
    for (size_t i = 0; i < aniso.size(); i += 2 * (aniso.size() / 14)) {
        REQUIRE(aniso[i].on);
        for (int c = 0; c < 6; c++) {
            const float v0 = aniso[i].dev[c];
            aniso[i].dev[c] = static_cast<float>(v0 + h);
            const double fp = engine.Evaluate(model, nullptr);
            aniso[i].dev[c] = static_cast<float>(v0 - h);
            const double fm = engine.Evaluate(model, nullptr);
            aniso[i].dev[c] = v0;
            const double fd = (fp - fm) / (2 * h);
            CAPTURE(i, c, fd, gu[i][c], max_g);
            CHECK(std::fabs(fd - gu[i][c]) < tolerance * std::max(std::fabs(fd), 0.05 * max_g));
        }
    }
}

// A twinned test case in P 4, whose lattice adds the twin law: the reflections of the group's ASU to 2.2 A with
// every fourth of the zone l = 1 left out, so that some twin mates are rows of their own, and the free set drawn
// on the lattice's holohedry (AssignRfreeFlags) so that no twin pair is split.
struct TwinCase {
    gemmi::UnitCell cell{30, 30, 40, 90, 90, 90};
    const gemmi::SpaceGroup &sg = *gemmi::find_spacegroup_by_name("P 4");
    gemmi::Op law;
    std::vector<MergedReflection> merged;
    RefinementReflections refl;

    TwinCase() {
        const std::vector<gemmi::Op> laws = RefinementTwinLaws(cell, sg);
        REQUIRE(laws.size() == 1);
        law = laws[0];
        merged = asu_reflections(cell, sg, 2.2);
        int i = 0;
        std::erase_if(merged, [&](const MergedReflection &r) { return r.l == 1 && i++ % 4 == 0; });
        AssignRfreeFlags(merged, sg, 0.05, 0,
                         UnitCell{static_cast<float>(cell.a), static_cast<float>(cell.b), static_cast<float>(cell.c),
                                  90, 90, 90});
        refl = PrepareRefinementReflections(merged, cell, sg, 2.2);
        CHECK(SetTwinLaw(refl, cell, sg, 2.2, law) == 0);
    }
};

// A shaken model refined against data made of the true one, on the CPU or a card.
void CheckRestrainedRecoversModel(bool gpu) {
    const gemmi::UnitCell cell(36, 40, 44, 90, 90, 90);
    const gemmi::SpaceGroup &sg = *gemmi::find_spacegroup_by_name("P 21 21 21");
    gemmi::Structure truth = residue_crystal({"PHE", "TRP", "DA", "DG", "TYR", "HOH", "HOH", "HOH"}, cell,
                                             "P 21 21 21", 11);
    gemmi::Structure start = truth;
    start.models[0] = shaken(truth.models[0], 0.25, 5.0, 12);
    std::vector<MergedReflection> merged = asu_reflections(cell, sg, 1.8);
    {
        RefinementReflections refl = PrepareRefinementReflections(merged, cell, sg, 1.8 * 0.999);
        auto cpu = MakeRefinementEngineCPU(cell, sg, 1.8 * 0.999, refl, 4);
        cpu->SetBlur(RefinementBlur(cell, sg, 1.8, 5.0));
        std::vector<std::complex<float>> f;
        cpu->Fcalc(truth.models[0], f);
        std::map<gemmi::Miller, double> amplitude;
        for (size_t m = 0; m < refl.Size(); m++)
            amplitude[refl.hkl[m]] = std::abs(f[m]);
        std::mt19937 rng(3);
        std::normal_distribution<double> noise(0.0, 0.03);
        for (MergedReflection &r : merged) {
            const auto it = amplitude.find(gemmi::Miller{{r.h, r.k, r.l}});
            r.F = it == amplitude.end() ? NAN : static_cast<float>(it->second * (1 + noise(rng)));
            r.sigmaF = 0.03f * r.F + 0.01f;
        }
    }
    Logger logger("RefinementTest");
    RefinementSettings settings;
    settings.gpu = gpu;
    settings.nthreads = 4;
    settings.weight_ladder = {0.0625};
    settings.adp_ladder = {4.0};
    settings.max_steps = 2;
    settings.final_ladder = {1.0};
    settings.riding_hydrogens = false;   // the data were made without them
    settings.solvent = true;
    const RefinementResult r = RefineModel(start, merged, cell, sg, 1.0, logger, settings);
    REQUIRE(r.ok);
    CHECK(r.on_gpu == gpu);
    CHECK(r.restrained_residues == 8);
    CHECK(r.r_free < 0.6 * r.r_free_start);
    CHECK(r.geometry.rmsd_bonds < r.geometry_start.rmsd_bonds);
    double rms = 0;
    std::vector<gemmi::Atom *> refined = atoms_of(r.model->models[0]);
    std::erase_if(refined, [](const gemmi::Atom *a) { return a->is_hydrogen(); });   // the riding hydrogens
    const std::vector<gemmi::Atom *> ref = atoms_of(truth.models[0]);
    REQUIRE(refined.size() == ref.size());   // the solvent build's placeholders not among them
    for (const gemmi::Chain &ch : r.model->models[0].chains)
        CHECK(ch.name != "~");
    for (size_t i = 0; i < ref.size(); i++)
        rms += refined[i]->pos.dist_sq(ref[i]->pos);
    rms = std::sqrt(rms / ref.size());
    CHECK(rms < 0.15);
    // the map coefficients as amplitude and phase: FWT, FWT_no_fill and DELFWT non-negative, their phases in
    // [0, 360); FWT filled where there is no FP, the other two missing there
    REQUIRE(r.maps);
    const auto &columns = r.maps->coefficients.columns;
    REQUIRE(columns[6].label == "FWT");
    REQUIRE(columns[8].label == "FWT_no_fill");
    REQUIRE(columns[10].label == "DELFWT");
    for (size_t c : {6, 8, 10})
        for (size_t i = 0; i < columns[c].values.size(); i++) {
            if (c != 6 && std::isnan(columns[3].values[i])) {
                CHECK(std::isnan(columns[c].values[i]));
                continue;
            }
            CHECK(columns[c].values[i] >= 0.0f);
            CHECK(columns[c + 1].values[i] >= 0.0f);
            CHECK(columns[c + 1].values[i] < 360.0f);
        }

    // one trial at a time instead of three side by side (sharing a card's tables, mask and scale fit): the same
    // model, bit for bit
    RefinementSettings one = settings;
    one.max_trials_at_once = 1;
    const RefinementResult s = RefineModel(start, merged, cell, sg, 1.0, logger, one);
    REQUIRE(s.ok);
    CHECK(s.on_gpu == gpu);
    CHECK(s.r_free == r.r_free);
    // the same trials kept, those run ahead where the slots take them left out
    CHECK(s.trials.size() == r.trials.size());
    CHECK(s.adp_trials.size() == r.adp_trials.size());
    CHECK(s.adp_model == r.adp_model);
    const std::vector<gemmi::Atom *> a_side = atoms_of(r.model->models[0]), a_one = atoms_of(s.model->models[0]);
    REQUIRE(a_one.size() == a_side.size());
    size_t same = 0;
    for (size_t i = 0; i < a_one.size(); i++)
        same += a_one[i]->pos.x == a_side[i]->pos.x && a_one[i]->pos.y == a_side[i]->pos.y &&
                a_one[i]->pos.z == a_side[i]->pos.z && a_one[i]->b_iso == a_side[i]->b_iso;
    CHECK(same == a_one.size());
    // and the maps and what is read off them after it
    CHECK(s.mean_fom == r.mean_fom);
    CHECK(s.difference_map_rms == r.difference_map_rms);
    REQUIRE(s.blobs.size() == r.blobs.size());
    for (size_t i = 0; i < s.blobs.size(); i++) {
        CHECK(s.blobs[i].centroid.dist(r.blobs[i].centroid) == 0.0);
        CHECK(s.blobs[i].score == r.blobs[i].score);
    }
    REQUIRE(s.solvent);
    REQUIRE(r.solvent);
    CHECK(s.solvent->size() == r.solvent->size());

    // cut short before the first weight trial: the model as placed comes back, no trial chosen
    const std::atomic<bool> cancel{true};
    settings.cancel = &cancel;
    const RefinementResult c = RefineModel(start, merged, cell, sg, 1.0, logger, settings);
    REQUIRE(c.ok);
    CHECK(c.cancelled);
    CHECK_FALSE(c.restrained);
    CHECK(c.trials.empty());
    CHECK(c.model != nullptr);
    CHECK_FALSE(r.cancelled);
}

}  // namespace
