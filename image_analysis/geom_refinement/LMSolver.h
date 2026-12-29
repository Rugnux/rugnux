// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only AND BSD-3-Clause

// The minimiser below follows Ceres Solver's trust-region Levenberg-Marquardt step for step - its
// options, its Jacobi scaling, its damping and radius updates, its stopping rules, its box projection,
// its projected Armijo line search on bounded problems and its SphereManifold - so that a problem moved
// off Ceres takes the same path to the same answer. Adapted from
// https://github.com/ceres-solver/ceres-solver (internal/ceres/trust_region_minimizer.cc,
// levenberg_marquardt_strategy.cc, trust_region_step_evaluator.cc, line_search.cc, polynomial.cc,
// include/ceres/internal/sphere_manifold_functions.h, householder_vector.h)
// Copyright 2023 Google Inc. All rights reserved.
// BSD-3-Clause, see licenses/ceres-solver.txt
//
// What it does NOT take from Ceres is the Jacobian: the caller hands over J^T J and J^T r directly,
// accumulated however it likes, and the minimiser never sees a row of J. Everything Ceres computes from
// the Jacobian - the column norms, the normal equations, the model cost change - is a function of those
// two alone. Only the options the crystal refinements use are reproduced: monotonic steps, no inner
// iterations, a dense Cholesky of the normal equations.

#pragma once

#include <functional>
#include <limits>
#include <vector>

#include <Eigen/Dense>

struct LMBlock {
    int offset = 0;        // into the ambient parameter vector
    int size = 0;          // ambient size, at most 3
    bool constant = false;
    bool sphere = false;   // Ceres' SphereManifold: the norm is kept, the tangent has size - 1 coordinates
    double lower[3] = {-std::numeric_limits<double>::max(), -std::numeric_limits<double>::max(),
                       -std::numeric_limits<double>::max()};
    double upper[3] = {std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
                       std::numeric_limits<double>::max()};

    int TangentSize() const { return constant ? 0 : (sphere ? size - 1 : size); }
};

struct LMOptions {
    int max_iterations = 50;
    double max_time_s = 1e9;
};

enum class LMTermination { Convergence, NoConvergence, Failure };

struct LMSummary {
    LMTermination termination = LMTermination::Failure;
    // Iterations as Ceres counts them in Summary::iterations: iteration 0 included.
    int iterations = 0;
    int evaluations = 0;
    int line_search_steps = 0;
    double initial_cost = 0.0;
    double final_cost = 0.0;

    bool IsSolutionUsable() const { return termination != LMTermination::Failure; }
};

// Ceres' SphereManifold<3> for a three-vector: the Householder reflection that takes x to the pole, the
// Plus that walks a tangent step along the sphere, and the 3x2 Jacobian of that Plus at zero step.
void SpherePlus3(const double x[3], const double delta[2], double out[3]);
void SpherePlusJacobian3(const double x[3], double jacobian[3][2]);

// The polynomial step-size choice of Ceres' Armijo line search, cubic interpolation.
struct LMLineSample {
    double x = 0.0;
    double value = 0.0;
    double gradient = 0.0;
    bool value_is_valid = false;
    bool gradient_is_valid = false;
};
double LMInterpolatedStepSize(const LMLineSample &lowerbound, const LMLineSample &previous,
                              const LMLineSample &current, double min_step, double max_step);

// eval is called as eval(x, cost, g, H): x the ambient parameters, cost 1/2 sum of squared
// residuals, and - where g and H are not null - the gradient J^T r and J^T J in the TANGENT coordinates
// of the non-constant blocks, in block order. It returns false where anything came out non-finite.
// x is updated in place on success; it is left untouched on failure.
using LMEvaluate = std::function<bool(const double *x, double &cost, Eigen::VectorXd *g, Eigen::MatrixXd *H)>;
LMSummary SolveLM(std::vector<double> &x_io, const std::vector<LMBlock> &blocks, const LMOptions &options,
                  const LMEvaluate &eval);
