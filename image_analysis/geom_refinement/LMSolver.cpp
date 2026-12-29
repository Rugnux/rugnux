// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only AND BSD-3-Clause

// Adapted from https://github.com/ceres-solver/ceres-solver (internal/ceres/trust_region_minimizer.cc,
// levenberg_marquardt_strategy.cc, trust_region_step_evaluator.cc, line_search.cc, polynomial.cc,
// include/ceres/internal/sphere_manifold_functions.h, householder_vector.h)
// Copyright 2023 Google Inc. All rights reserved.
// BSD-3-Clause, see licenses/ceres-solver.txt

#include "LMSolver.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include <Eigen/Eigenvalues>

namespace {
    void HouseholderVector3(const double x[3], double v[3], double &beta) {
        const double sigma = x[0] * x[0] + x[1] * x[1];
        v[0] = x[0];
        v[1] = x[1];
        v[2] = 1.0;
        beta = 0.0;
        const double x_pivot = x[2];
        if (sigma <= std::numeric_limits<double>::epsilon()) {
            if (x_pivot < 0.0)
                beta = 2.0;
            return;
        }
        const double mu = std::sqrt(x_pivot * x_pivot + sigma);
        const double v_pivot = (x_pivot <= 0.0) ? x_pivot - mu : -sigma / (x_pivot + mu);
        beta = 2.0 * v_pivot * v_pivot / (sigma + v_pivot * v_pivot);
        v[0] /= v_pivot;
        v[1] /= v_pivot;
    }

    double Norm3(const double x[3]) {
        return std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    }

    using Vector = Eigen::VectorXd;
    using Matrix = Eigen::MatrixXd;

    double EvaluatePolynomial(const Vector &polynomial, double x) {
        double v = 0.0;
        for (int i = 0; i < polynomial.size(); ++i)
            v = v * x + polynomial(i);
        return v;
    }

    void BalanceCompanionMatrix(Matrix &companion_matrix) {
        Matrix offdiagonal = companion_matrix;
        offdiagonal.diagonal().setZero();
        const int degree = static_cast<int>(companion_matrix.rows());
        const double gamma = 0.9;
        bool scaling_has_changed;
        do {
            scaling_has_changed = false;
            for (int i = 0; i < degree; ++i) {
                const double col_norm = offdiagonal.col(i).lpNorm<1>();
                if (std::fpclassify(col_norm) != FP_ZERO) {
                    const double row_norm = offdiagonal.row(i).lpNorm<1>();
                    int exponent = 0;
                    std::frexp(row_norm / col_norm, &exponent);
                    exponent /= 2;
                    if (exponent != 0) {
                        const double scaled_col_norm = std::ldexp(col_norm, exponent);
                        const double scaled_row_norm = std::ldexp(row_norm, -exponent);
                        if (scaled_col_norm + scaled_row_norm < gamma * (col_norm + row_norm)) {
                            scaling_has_changed = true;
                            offdiagonal.row(i) *= std::ldexp(1.0, -exponent);
                            offdiagonal.col(i) *= std::ldexp(1.0, exponent);
                        }
                    }
                }
            }
        } while (scaling_has_changed);
        offdiagonal.diagonal() = companion_matrix.diagonal();
        companion_matrix = offdiagonal;
    }

    // Real parts of the roots, as Ceres' FindPolynomialRoots (the imaginary parts are not used here).
    bool FindPolynomialRoots(const Vector &polynomial_in, Vector &real) {
        if (polynomial_in.size() == 0)
            return false;
        int lead = 0;
        while (lead < polynomial_in.size() - 1 && polynomial_in(lead) == 0.0)
            ++lead;
        Vector polynomial = polynomial_in.tail(polynomial_in.size() - lead);
        const int degree = static_cast<int>(polynomial.size()) - 1;
        if (degree == 0) {
            real.resize(0);
            return true;
        }
        if (degree == 1) {
            real.resize(1);
            real(0) = -polynomial(1) / polynomial(0);
            return true;
        }
        if (degree == 2) {
            const double a = polynomial(0);
            const double b = polynomial(1);
            const double c = polynomial(2);
            const double D = b * b - 4 * a * c;
            const double sqrt_D = std::sqrt(std::fabs(D));
            real.setZero(2);
            if (D >= 0) {
                if (b >= 0) {
                    real(0) = (-b - sqrt_D) / (2.0 * a);
                    real(1) = (2.0 * c) / (-b - sqrt_D);
                } else {
                    real(0) = (2.0 * c) / (-b + sqrt_D);
                    real(1) = (-b + sqrt_D) / (2.0 * a);
                }
            } else {
                real(0) = -b / (2.0 * a);
                real(1) = -b / (2.0 * a);
            }
            return true;
        }
        polynomial /= polynomial(0);
        Matrix companion = Matrix::Zero(degree, degree);
        companion.diagonal(-1).setOnes();
        companion.col(degree - 1) = -polynomial.reverse().head(degree);
        BalanceCompanionMatrix(companion);
        Eigen::EigenSolver<Matrix> solver(companion, false);
        if (solver.info() != Eigen::Success)
            return false;
        real = solver.eigenvalues().real();
        return true;
    }

    void MinimizePolynomial(const Vector &polynomial, double x_min, double x_max,
                            double &optimal_x, double &optimal_value) {
        optimal_x = (x_min + x_max) / 2.0;
        optimal_value = EvaluatePolynomial(polynomial, optimal_x);
        const double x_min_value = EvaluatePolynomial(polynomial, x_min);
        if (x_min_value < optimal_value) {
            optimal_value = x_min_value;
            optimal_x = x_min;
        }
        const double x_max_value = EvaluatePolynomial(polynomial, x_max);
        if (x_max_value < optimal_value) {
            optimal_value = x_max_value;
            optimal_x = x_max;
        }
        if (polynomial.rows() <= 2)
            return;

        const int degree = static_cast<int>(polynomial.rows()) - 1;
        Vector derivative(degree);
        for (int i = 0; i < degree; ++i)
            derivative(i) = (degree - i) * polynomial(i);
        Vector roots_real;
        if (!FindPolynomialRoots(derivative, roots_real))
            return;
        for (int i = 0; i < roots_real.rows(); ++i) {
            const double root = roots_real(i);
            if (root < x_min || root > x_max)
                continue;
            const double value = EvaluatePolynomial(polynomial, root);
            if (value < optimal_value) {
                optimal_value = value;
                optimal_x = root;
            }
        }
    }

    Vector FindInterpolatingPolynomial(const std::vector<LMLineSample> &samples) {
        int num_constraints = 0;
        for (const auto &s: samples)
            num_constraints += (s.value_is_valid ? 1 : 0) + (s.gradient_is_valid ? 1 : 0);
        const int degree = num_constraints - 1;
        Matrix lhs = Matrix::Zero(num_constraints, num_constraints);
        Vector rhs = Vector::Zero(num_constraints);
        int row = 0;
        for (const auto &s: samples) {
            if (s.value_is_valid) {
                for (int j = 0; j <= degree; ++j)
                    lhs(row, j) = std::pow(s.x, degree - j);
                rhs(row) = s.value;
                ++row;
            }
            if (s.gradient_is_valid) {
                for (int j = 0; j < degree; ++j)
                    lhs(row, j) = (degree - j) * std::pow(s.x, degree - j - 1);
                rhs(row) = s.gradient;
                ++row;
            }
        }
        Eigen::FullPivLU<Matrix> lu(lhs);
        return lu.setThreshold(0.0).solve(rhs);
    }
}

void SpherePlus3(const double x[3], const double delta[2], double out[3]) {
    const double norm_delta = std::sqrt(delta[0] * delta[0] + delta[1] * delta[1]);
    if (norm_delta == 0.0) {
        out[0] = x[0];
        out[1] = x[1];
        out[2] = x[2];
        return;
    }
    double v[3], beta;
    HouseholderVector3(x, v, beta);
    const double sin_delta_by_delta = std::sin(norm_delta) / norm_delta;
    const double y[3] = {sin_delta_by_delta * delta[0], sin_delta_by_delta * delta[1], std::cos(norm_delta)};
    const double vy = v[0] * y[0] + v[1] * y[1] + v[2] * y[2];
    const double x_norm = Norm3(x);
    for (int i = 0; i < 3; i++)
        out[i] = x_norm * (y[i] - v[i] * (beta * vy));
}

void SpherePlusJacobian3(const double x[3], double jacobian[3][2]) {
    double v[3], beta;
    HouseholderVector3(x, v, beta);
    const double x_norm = Norm3(x);
    for (int i = 0; i < 2; ++i)
        for (int r = 0; r < 3; ++r)
            jacobian[r][i] = (-beta * v[i] * v[r] + (r == i ? 1.0 : 0.0)) * x_norm;
}

double LMInterpolatedStepSize(const LMLineSample &lowerbound, const LMLineSample &previous,
                              const LMLineSample &current, double min_step, double max_step) {
    if (!current.value_is_valid)
        return std::min(std::max(current.x * 0.5, min_step), max_step);

    std::vector<LMLineSample> samples{lowerbound, current};
    if (previous.value_is_valid)
        samples.push_back(previous);

    const Vector polynomial = FindInterpolatingPolynomial(samples);
    double step = 0.0, value = 0.0;
    MinimizePolynomial(polynomial, min_step, max_step, step, value);
    for (const auto &s: samples) {
        if (s.x < min_step || s.x > max_step)
            continue;
        const double v = EvaluatePolynomial(polynomial, s.x);
        if (v < value) {
            step = s.x;
            value = v;
        }
    }
    return step;
}

LMSummary SolveLM(std::vector<double> &x_io, const std::vector<LMBlock> &blocks, const LMOptions &options,
                  const LMEvaluate &eval) {
    using Vec = Eigen::VectorXd;
    using Mat = Eigen::MatrixXd;
    constexpr double kMax = std::numeric_limits<double>::max();

    // Ceres' defaults, which is what the callers always ran with.
    constexpr double initial_radius = 1e4;
    constexpr double max_radius = 1e16;
    constexpr double min_radius = 1e-32;
    constexpr double min_relative_decrease = 1e-3;
    constexpr double min_lm_diagonal = 1e-6;
    constexpr double max_lm_diagonal = 1e32;
    constexpr int max_consecutive_invalid_steps = 5;
    constexpr double function_tolerance = 1e-6;
    constexpr double gradient_tolerance = 1e-10;
    constexpr double parameter_tolerance = 1e-8;
    constexpr double sufficient_decrease = 1e-4;
    constexpr double max_step_contraction = 1e-3;
    constexpr double min_step_contraction = 0.6;
    constexpr double min_line_search_step = 1e-9;
    constexpr int max_line_search_iterations = 20;

    const auto start = std::chrono::steady_clock::now();
    LMSummary summary;

    int n = 0;
    bool constrained = false;
    for (const auto &b: blocks) {
        for (int j = 0; j < b.size; j++)
            if (!std::isfinite(x_io[b.offset + j]))
                return summary;
        n += b.TangentSize();
        for (int j = 0; j < b.size; j++) {
            if (b.constant) {
                if (x_io[b.offset + j] < b.lower[j] || x_io[b.offset + j] > b.upper[j])
                    return summary;
            } else {
                if (b.lower[j] >= b.upper[j])
                    return summary;
                if (b.lower[j] > -kMax || b.upper[j] < kMax)
                    constrained = true;
            }
        }
    }

    // x (+) delta, block by block, projected onto the bounds - Ceres' ParameterBlock::Plus.
    const auto plus = [&](const Vec &x, const Vec &delta, Vec &out) {
        out = x;
        int t = 0;
        for (const auto &b: blocks) {
            if (b.constant)
                continue;
            if (b.sphere) {
                SpherePlus3(x.data() + b.offset, delta.data() + t, out.data() + b.offset);
            } else {
                for (int j = 0; j < b.size; j++)
                    out[b.offset + j] = x[b.offset + j] + delta[t + j];
            }
            for (int j = 0; j < b.size; j++) {
                out[b.offset + j] = std::max(out[b.offset + j], b.lower[j]);
                out[b.offset + j] = std::min(out[b.offset + j], b.upper[j]);
            }
            t += b.TangentSize();
        }
    };
    // Norms over the parameters Ceres keeps in its state: the non-constant blocks only.
    const auto free_norm = [&](const Vec &v) {
        double s = 0.0;
        for (const auto &b: blocks)
            if (!b.constant)
                for (int j = 0; j < b.size; j++)
                    s += v[b.offset + j] * v[b.offset + j];
        return std::sqrt(s);
    };
    const auto free_max_norm = [&](const Vec &v) {
        double m = 0.0;
        for (const auto &b: blocks)
            if (!b.constant)
                for (int j = 0; j < b.size; j++)
                    m = std::max(m, std::fabs(v[b.offset + j]));
        return m;
    };

    Vec x = Eigen::Map<const Vec>(x_io.data(), static_cast<Eigen::Index>(x_io.size()));
    if (constrained) {
        Vec projected;
        plus(x, Vec::Zero(n), projected);
        x = projected;
    }

    // One evaluation point with everything Ceres computes there.
    struct Point {
        Vec x;
        double cost = kMax;
        Vec g;
        Mat H;
        bool valid = false;
    };
    const auto evaluate = [&](const Vec &at, Point &p) {
        p.x = at;
        p.g.setZero(n);
        p.H.setZero(n, n);
        summary.evaluations++;
        p.valid = eval(at.data(), p.cost, &p.g, &p.H) && std::isfinite(p.cost);
        if (!p.valid)
            p.cost = kMax;
    };

    Point cur;
    evaluate(x, cur);
    if (!cur.valid)
        return summary;
    summary.initial_cost = cur.cost;

    // Jacobi scaling, fixed from the Jacobian at the starting point.
    Vec scale(n);
    for (int i = 0; i < n; i++)
        scale[i] = 1.0 / (1.0 + std::sqrt(cur.H(i, i)));

    Vec gs, neg_g, projected;
    Mat Hs;
    double gradient_max_norm = 0.0;
    const auto take_point = [&]() {
        gs = scale.cwiseProduct(cur.g);
        Hs = scale.asDiagonal() * cur.H * scale.asDiagonal();
        neg_g = -cur.g;
        plus(cur.x, neg_g, projected);
        gradient_max_norm = free_max_norm(cur.x - projected);
    };
    take_point();

    double radius = initial_radius;
    double decrease_factor = 2.0;
    bool reuse_diagonal = false;
    Vec diagonal(n);
    int consecutive_invalid = 0;
    bool any_successful_step = false;
    bool step_successful = true;   // iteration 0
    int iteration = 0;

    Point trial;   // the last point the line search evaluated, reused as the candidate when it is one

    const auto step_rejected = [&]() {
        radius = radius / decrease_factor;
        decrease_factor *= 2.0;
        reuse_diagonal = true;
    };

    const auto finish = [&](LMTermination t) {
        summary.termination = t;
        summary.final_cost = cur.cost;
        if (t != LMTermination::Failure)
            for (int i = 0; i < x.size(); i++)
                x_io[i] = cur.x[i];
        return summary;
    };

    for (;;) {
        // FinalizeIterationAndCheckIfMinimizerCanContinue
        summary.iterations++;
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()
            >= options.max_time_s)
            return finish(LMTermination::NoConvergence);
        if (iteration >= options.max_iterations)
            return finish(LMTermination::NoConvergence);
        if (step_successful && gradient_max_norm <= gradient_tolerance)
            return finish(LMTermination::Convergence);
        if (radius <= min_radius)
            return finish(LMTermination::Convergence);

        iteration++;
        step_successful = false;

        // ComputeTrustRegionStep: the damped normal equations of the scaled Jacobian.
        if (!reuse_diagonal)
            for (int i = 0; i < n; i++)
                diagonal[i] = std::min(std::max(Hs(i, i), min_lm_diagonal), max_lm_diagonal);
        Mat lhs = Hs;
        for (int i = 0; i < n; i++) {
            const double d = std::sqrt(diagonal[i] / radius);
            lhs(i, i) += d * d;
        }
        reuse_diagonal = true;
        Eigen::LLT<Mat, Eigen::Upper> llt(lhs);
        bool step_valid = false;
        Vec step;
        double model_cost_change = 0.0;
        if (llt.info() == Eigen::Success) {
            step = -llt.solve(gs);
            if (step.allFinite()) {
                model_cost_change = -(step.dot(gs) + 0.5 * step.dot(Hs * step));
                step_valid = model_cost_change > 0.0;
            }
        }
        if (!step_valid) {
            if (++consecutive_invalid >= max_consecutive_invalid_steps)
                return finish(LMTermination::Failure);
            step_rejected();
            continue;
        }
        consecutive_invalid = 0;
        Vec delta = step.cwiseProduct(scale);

        bool have_trial = false;
        if (constrained) {
            // Projected Armijo line search along delta, cubic interpolation.
            const double initial_gradient = cur.g.dot(delta);
            const double direction_max_norm = delta.lpNorm<Eigen::Infinity>();
            LMLineSample initial{0.0, cur.cost, initial_gradient, true, true};
            LMLineSample previous, current;
            const auto line_eval = [&](double alpha, LMLineSample &s) {
                s = LMLineSample{};
                s.x = alpha;
                Vec moved;
                plus(cur.x, Vec(alpha * delta), moved);
                evaluate(moved, trial);
                have_trial = true;
                if (!trial.valid)
                    return;
                s.value = trial.cost;
                s.value_is_valid = true;
                s.gradient = delta.dot(trial.g);
                s.gradient_is_valid = std::isfinite(s.gradient);
            };
            line_eval(1.0, current);
            bool success = true;
            int ls_iterations = 0;
            while (!current.value_is_valid
                   || current.value > initial.value + sufficient_decrease * initial_gradient * current.x) {
                ++ls_iterations;
                if (ls_iterations >= max_line_search_iterations) {
                    success = false;
                    break;
                }
                const double alpha = LMInterpolatedStepSize(initial, previous, current,
                                                            max_step_contraction * current.x,
                                                            min_step_contraction * current.x);
                if (alpha * direction_max_norm < min_line_search_step) {
                    success = false;
                    break;
                }
                previous = current;
                line_eval(alpha, current);
            }
            summary.line_search_steps += ls_iterations;
            if (success)
                delta *= current.x;
        }

        // ComputeCandidatePointAndEvaluateCost
        Vec candidate_x;
        plus(cur.x, delta, candidate_x);
        Point cand;
        if (have_trial && trial.x == candidate_x)
            cand = std::move(trial);
        else
            evaluate(candidate_x, cand);

        if (any_successful_step) {
            const double step_norm = free_norm(cur.x - cand.x);
            if (step_norm <= parameter_tolerance * (free_norm(cur.x) + parameter_tolerance))
                return finish(LMTermination::Convergence);
        }
        if (std::fabs(cur.cost - cand.cost) <= function_tolerance * cur.cost)
            return finish(LMTermination::Convergence);

        const double relative_decrease = (cand.cost >= kMax)
                                             ? std::numeric_limits<double>::lowest()
                                             : (cur.cost - cand.cost) / model_cost_change;
        if (relative_decrease > min_relative_decrease) {
            any_successful_step = true;
            step_successful = true;
            cur = std::move(cand);
            take_point();
            radius = radius / std::max(1.0 / 3.0, 1.0 - std::pow(2.0 * relative_decrease - 1.0, 3));
            radius = std::min(max_radius, radius);
            decrease_factor = 2.0;
            reuse_diagonal = false;
        } else {
            step_rejected();
        }
    }
}
