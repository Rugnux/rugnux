// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only AND MPL-2.0

// FormFactorCoef::calculate_sf follows GEMMI's formfact.hpp (https://github.com/project-gemmi/gemmi/blob/master/include/gemmi/formfact.hpp)
// (c) Global Phasing Ltd., Mozilla Public License Version 2.0

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

#include "gemmi/c4322.hpp"     // electron form factors
#include "gemmi/dencalc.hpp"   // DensityCalculator
#include "gemmi/grid.hpp"
#include "gemmi/it92.hpp"      // IT92 x-ray form factors
#include "gemmi/model.hpp"

// gemmi's gridding of a model - the density of DensityCalculator::put_model_density_on_grid() and the
// bulk-solvent mask of SolventMasker(AtomicRadiiSet::Refmac).put_mask_on_grid() - spread over
// `nthreads` threads of ParallelFor's pool. Every grid point receives the same operations in the same
// order as in gemmi's serial loops, so the grids are the same on any number of threads: the mask is gemmi's
// bit for bit, the density gemmi's but for the last bits (its points are placed in single precision, as the
// Apple GPU places them).

// The points gemmi's Grid::symmetrize() reduces the orbits of this grid's size and space group into
// (empty in P1). Both functions below take them, for a grid of the same size.
std::vector<size_t> OrbitLeaders(const gemmi::Grid<float> &grid, size_t nthreads);

// An atom's scattering factor as a sum of five Gaussians, sum a_i exp(-b_i stol2), whatever the radiation: the X-ray
// table's four and its constant (a fifth with b = 0), the electron table's five. gemmi's coefficients, so that its
// density and gradient code takes them; on X-ray data the numbers are those of gemmi::IT92 to the bit.
template <class Real>
struct FormFactorCoef : gemmi::GaussianCoef<5, 0, Real> {
    // argument: (sin(theta)/lambda)^2. The fifth term first, as gemmi's IT92 coefficients add their constant.
    Real calculate_sf(Real stol2) const {
        Real sf = this->a(4) * std::exp(-this->b(4) * stol2);
        for (int i = 0; i < 4; ++i)
            sf += this->a(i) * std::exp(-this->b(i) * stol2);
        return sf;
    }
};

// Which scattering factors the model's atoms are given: X-ray ones unless told the data were measured with electrons.
// One choice for the process, as gemmi's own tables are switched: a run's data are of one kind, and everything that
// computes from the model - structure factors, gradients, maps, the molecular replacement - has to take the same
// table. The program sets it once, before anything is computed from a model (rugnux: --electron, or the input's
// own electron source; jfjoch_broker: the source of the instrument, at the start of each collection); nothing in the
// library changes it.
void UseElectronFormFactors(bool electrons);
bool ElectronFormFactors();

// The table the model's atoms scatter with, as gemmi::DensityCalculator takes one.
//  - X-rays: International Tables for Crystallography vol. C (1992), table 6.1.1.4 (gemmi::IT92), with its ions.
//  - electrons: the neutral atoms' elastic scattering factors of International Tables for Crystallography vol. C,
//    table 4.3.2.2 (gemmi::C4322), whatever the atom's charge. They are held on the scale at which a water molecule
//    scatters at s = 0 as its ten electrons: one factor over the whole table, which the model's overall scale takes
//    up, and which leaves the bulk solvent's density (k_sol) and the cutoff of an atom's density in the units the
//    X-ray table gives them.
// Peng, Ren, Dudarev & Whelan (1996) Acta Cryst. A52, 257-276
template <class Real>
struct FormFactors {
    using Coef = FormFactorCoef<Real>;

    // The neutral atom's, as gemmi's IT92::get() gives by default.
    static const Coef &get(gemmi::El el, signed char /*charge*/ = 0, int /*serial*/ = 0) {
        if (ElectronFormFactors())
            return Electron()[&gemmi::C4322<Real>::get(el) - gemmi::C4322<Real>::data];
        return Xray()[&gemmi::IT92<Real>::get(el, 0) - gemmi::IT92<Real>::data];
    }

    // The ion's where the X-ray table has that ion (Mg2+, Na1+, Cl1- ...), the neutral atom's otherwise. gemmi's own
    // lookup takes the neutral atom whatever the charge unless its global ignore_charge is turned off; this one does
    // not depend on it.
    static const Coef &ion(gemmi::El el, signed char charge) {
        using T = gemmi::IT92<Real>;
        if (charge != 0 && !ElectronFormFactors())
            for (size_t i = 0; i < std::size(T::ion_list); i++)
                if (T::ion_list[i] == std::pair<gemmi::El, signed char>(el, charge))
                    return Xray()[99 + i];
        return get(el);
    }

private:
    static const std::vector<Coef> &Xray() {
        static const std::vector<Coef> table = [] {
            std::vector<Coef> t;
            for (const auto &x : gemmi::IT92<Real>::data) {
                Coef c;
                for (int i = 0; i < 4; i++) {
                    c.coefs[i] = x.a(i);
                    c.coefs[5 + i] = x.b(i);
                }
                c.coefs[4] = x.c();
                c.coefs[9] = 0;
                t.push_back(c);
            }
            return t;
        }();
        return table;
    }

    static const std::vector<Coef> &Electron() {
        static const std::vector<Coef> table = [] {
            const auto &o = gemmi::C4322<Real>::get(gemmi::El::O), &h = gemmi::C4322<Real>::get(gemmi::El::H);
            const Real water = 10 / (o.calculate_sf(0) + 2 * h.calculate_sf(0));
            std::vector<Coef> t;
            for (const auto &e : gemmi::C4322<Real>::data) {
                Coef c;
                for (int i = 0; i < 5; i++) {
                    c.coefs[i] = water * e.a(i);
                    c.coefs[5 + i] = e.b(i);
                }
                t.push_back(c);
            }
            return t;
        }();
        return table;
    }
};

// The model's density on a grid, as gemmi computes it, with the atoms' scattering factors from FormFactors.
using ModelDensityCalculator = gemmi::DensityCalculator<FormFactors<float>, float>;

template <class Real>
const FormFactorCoef<Real> &IonFormFactor(gemmi::El el, signed char charge) {
    return FormFactors<Real>::ion(el, charge);
}

// The B an anisotropic atom's density is cut at the radius of: its largest eigenvalue (of 8 pi^2 U plus the blur), so
// that the density is cut where it falls to the cutoff along its widest axis. gemmi takes the largest diagonal element,
// which a U with large off-diagonal elements leaves short of that axis.
template <typename Real>
Real AnisoRadiusB(const gemmi::SMat33<Real> &aniso_b) {
    const gemmi::SMat33<double> m{aniso_b.u11, aniso_b.u22, aniso_b.u33, aniso_b.u12, aniso_b.u13, aniso_b.u23};
    const std::array<double, 3> ev = m.calculate_eigenvalues();
    return static_cast<Real>(std::max({ev[0], ev[1], ev[2], double(aniso_b.u11), double(aniso_b.u22), double(aniso_b.u33)}));
}

// `dc` set up as for put_model_density_on_grid(): d_min, rate, blur, the grid's cell and group. On macOS the
// Apple GPU puts the density on the grid (ModelDensityMetal.h), to the same bits; `gpu` false keeps it on the
// CPU. `ion_charges`: each atom scatters as the ion its charge makes it (IonFormFactor), not as gemmi's
// put_model_density_on_grid() takes it, neutral.
void PutModelDensityOnGrid(ModelDensityCalculator &dc, const gemmi::Model &model,
                           const std::vector<size_t> &orbit_leaders, size_t nthreads, bool gpu = true,
                           bool ion_charges = false);

// `grid` sized, with its cell and group set. On macOS the Apple GPU shrinks the mask (ShrinkMaskMetal.h), to the
// same bits; `gpu` false keeps it on the CPU.
void PutMaskOnGrid(gemmi::Grid<float> &grid, const gemmi::Model &model, const std::vector<size_t> &orbit_leaders,
                   size_t nthreads, bool gpu = true);

// The step a bulk-solvent mask's grid is held below. The mask's shrink (0.8 A, the Refmac radii) reaches no grid point
// on a coarser grid and is skipped, and the macromolecule keeps the whole 1.0 A probe: some 5-10% of the cell's solvent
// lost, 0.015-0.03 of R-free on deposited models. Below the shrink radius the R-factors no longer depend on the step.
constexpr double MASK_SPACING_SHRINK = 0.75;   // A

// The grid of a bulk-solvent mask for structure factors to d_min (sizes, cell and group set, no values): at `spacing`,
// but never coarser than MASK_SPACING_SHRINK nor than the density's own grid at rate 1.5 (d_min / 3), which it then
// is - set_size_from_spacing()'s size for d_min / 3.
gemmi::Grid<float> SolventMaskGrid(const gemmi::UnitCell &cell, const gemmi::SpaceGroup &sg, double d_min,
                                   double spacing);

// The number of points of the grid a model's structure factors to d_min are computed on at DensityCalculator's
// `rate` (a spacing of d_min / (2 rate)) in this cell and space group: the grid's size, without making it.
size_t ModelGridPoints(const gemmi::UnitCell &cell, const gemmi::SpaceGroup *sg, double d_min, double rate = 1.5);

// What computing a model's structure factors on the CPU holds at its peak, per point of that grid: the density
// and the bulk-solvent mask grids, and for each of them its transform's input copy, spectrum and coefficients,
// with the two made at once (ModelFitter::ComputeFactors, ModelValidation.cpp).
constexpr size_t MODEL_FACTORS_BYTES_PER_GRID_POINT = 32;
// What a molecular-replacement placement's structure factors and rigid body hold on the CPU at their peak, per
// point of that grid: measured at under half of the above.
constexpr size_t MODEL_PLACEMENT_BYTES_PER_GRID_POINT = 16;
