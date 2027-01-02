// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only

#include <catch2/catch_all.hpp>

#include "SideChainFieldTestData.h"

TEST_CASE("SideChainField_single_precision_likelihood", "[Refinement]") {
    // AmplitudeMisfit is AmplitudeNegLogLikelihood without ln(var), to single precision, from weak to very strong
    for (const bool centric : {false, true})
        for (const double var : {0.5, 30.0, 4e3, 1e6})
            for (double fo = 0; fo < 60; fo += 0.37)
                for (double fc = 0; fc < 60; fc += 0.41) {
                    const double s = std::sqrt(var);
                    double dfc = 0;
                    const double exact = refine_math::AmplitudeNegLogLikelihood<double>(fo * s, fc * s / 0.8, 0.8, var,
                                                                                         centric, dfc) -
                                         (centric ? 0.5 : 1.0) * std::log(var);
                    const double single = refine_math::AmplitudeMisfit(static_cast<float>(fo * s), static_cast<float>(fc * s),
                                                                       static_cast<float>(var), centric);
                    if (std::abs(single - exact) > 1e-6 * (1 + std::abs(exact)) + 2e-7 * std::abs(fo - fc) * (fo + fc))
                        FAIL_CHECK("fo " << fo << " fc " << fc << " var " << var << ": " << single << " " << exact);
                }
}

TEST_CASE("SideChainField_direct_sum_matches_gemmi", "[Refinement]") {
    // the centred groups' translations are not among the operators but in the form factors (FieldFormFactor)
    const gemmi::Structure st = box(lysine(-60, 180, 180, 60), GENERATE("P 21 21 21", "I 2 2 2", "F 2 2 2"));
    const FieldReflections fr = reflections(st);
    REQUIRE(fr.Size() > 200);
    FieldStates states;
    states.Add(all_atoms(st));
    auto cpu = MakeSideChainFieldEvaluatorCPU(fr, FieldOperators(*st.find_spacegroup()), elements(st), 2);
    const std::vector<std::complex<float>> f = cpu->Contribution(states, 0);
    gemmi::StructureFactorCalculator<gemmi::IT92<float>> calc(st.cell);
    double num = 0, den = 0;
    for (size_t m = 0; m < fr.Size(); m++) {
        const gemmi::Miller hkl{static_cast<int>(fr.hkl[m][0]), static_cast<int>(fr.hkl[m][1]), static_cast<int>(fr.hkl[m][2])};
        const std::complex<double> ref = calc.calculate_sf_from_model(st.models[0], hkl);
        num += std::norm(std::complex<double>(f[m]) - ref);
        den += std::norm(ref);
    }
    CHECK(std::sqrt(num / den) < 1e-4);
}

TEST_CASE("SideChainField_recovers_the_rotamer_the_data_hold", "[Refinement]") {
    // the data: |F| of the lysine at one rotamer; the model starts at another
    const gemmi::Structure truth = box(lysine(180, 180, 180, 180));
    FieldReflections fr = reflections(truth);
    FieldStates truth_state;
    truth_state.Add(all_atoms(truth));
    const std::vector<FormFactor> ff = elements(truth);
    const std::vector<std::array<float, 12>> ops = FieldOperators(*truth.find_spacegroup());
    {
        auto e = MakeSideChainFieldEvaluatorCPU(fr, ops, ff, 2);
        const std::vector<std::complex<float>> f = e->Contribution(truth_state, 0);
        for (size_t m = 0; m < fr.Size(); m++)
            fr.fo[m] = std::abs(f[m]);
    }
    const gemmi::Structure start = box(lysine(-60, 180, 60, 180));
    const std::vector<int> element_of = {1, 0, 0, 2, 0, 0, 0, 0, 1};
    const std::vector<char> refinable(9, 1);
    auto run = [&](SideChainFieldEvaluator &e) {
        FieldStates s;
        s.Add(all_atoms(start));
        e.SetTotal(e.Contribution(s, 0));
        return OptimiseSideChainField(start, element_of, refinable, {}, 1.0, fr.Size(), e);
    };
    auto cpu = MakeSideChainFieldEvaluatorCPU(fr, ops, ff, 2);
    const SideChainFieldResult r = run(*cpu);
    REQUIRE(r.candidates == 1);
    REQUIRE(r.moves.size() == 1);
    REQUIRE(!r.moves[0].absent);
    REQUIRE(r.moves[0].chi_after.size() == 4);
    for (double chi : r.moves[0].chi_after)
        CHECK(std::abs(std::remainder(chi - 180.0, 360.0)) < 1.0);
    CHECK(r.energy_after < r.energy_before);
}

namespace {

// An evaluator that puts the first residue it is asked about in its first rotamer and prefers nothing after that.
class FirstMoveEvaluator : public SideChainFieldEvaluator {
public:
    int calls = 0;
    void SetTotal(const std::vector<std::complex<float>> &) override {}
    std::vector<double> Evaluate(const FieldStates &states) override {
        std::vector<double> energy(states.Combos(), 0.0);
        if (calls++ == 0)
            energy[1] = -1e6;
        return energy;
    }
    void Move(const FieldStates &, int) override {}
    std::vector<std::complex<float>> Contribution(const FieldStates &, int) override { return {}; }
};

}  // namespace

TEST_CASE("SideChainField_revisits_every_residue_near_a_move", "[Refinement]") {
    // Two lysines in a P1 box. The first is moved in the first sweep; the second has an atom 5.5 A from the first's
    // side chain, closer than the 6 A within which a move has a residue visited again, so the second sweep visits
    // both. The two atoms are placed with a whole cell of a neighbour search built for 5 A between them.
    const double edge = 41.0, search_cell = edge / 8;
    gemmi::Residue first = lysine(180, 180, 180, 180), second = lysine(180, 180, 180, 180);
    second.seqid = gemmi::SeqId(2, ' ');
    const SideChain sc = *MakeSideChain(first);
    const std::vector<double> rotamer = SideChainRotamers("LYS", 4)[0];
    const std::vector<gemmi::Position> turned = sc.Build(rotamer);
    // the side chain's atom farthest along x, as given or as moved, and the second residue's atom least along x
    gemmi::Position tip = sc.pos[0], low = sc.pos[0];
    tip.x = -INFINITY;
    for (size_t i = 0; i < sc.pos.size(); i++) {
        if (sc.depth[i] >= 2)
            for (const gemmi::Position &p : {sc.pos[i], turned[i]})
                if (p.x > tip.x)
                    tip = p;
        if (sc.pos[i].x < low.x)
            low = sc.pos[i];
    }
    const gemmi::Position to_edge(2 * search_cell - 0.1 - tip.x, 0, 0);
    for (gemmi::Atom &a : first.atoms)
        a.pos += to_edge;
    for (gemmi::Atom &a : second.atoms)
        a.pos += tip - low + gemmi::Position(5.5, 0, 0) + to_edge;

    gemmi::Structure st = box(first, "P 1");
    st.cell = gemmi::UnitCell(edge, edge, edge, 90, 90, 90);
    st.setup_cell_images();
    st.models[0].chains[0].residues.push_back(second);

    FirstMoveEvaluator evaluator;
    const SideChainFieldResult r = OptimiseSideChainField(st, std::vector<int>(18, 0), std::vector<char>(18, 1), {}, 1.0,
                                                          1, evaluator);
    REQUIRE(r.candidates == 2);
    REQUIRE(r.moves.size() == 1);
    REQUIRE(r.moves[0].name == "LYS A1");
    REQUIRE(r.moves[0].chi_after == rotamer);
    CHECK(r.sweeps == 2);
    CHECK(evaluator.calls == 4);   // both residues in either sweep
}
