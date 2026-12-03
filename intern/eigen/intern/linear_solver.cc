/* SPDX-FileCopyrightText: 2004 Bruno Levy
 * SPDX-FileCopyrightText: 2005-2015 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup intern_eigen
 * Sparse linear solver.
 */

#include "eigen_capi.h"

#include <Eigen/Sparse>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>

/* Eigen data structures */

using EigenSparseMatrix = Eigen::SparseMatrix<double, Eigen::ColMajor>;
using EigenSparseLU = Eigen::SparseLU<EigenSparseMatrix>;
using EigenSparseLDLT =
    Eigen::SimplicialLDLT<EigenSparseMatrix, Eigen::Lower, Eigen::AMDOrdering<int>>;
using EigenVectorX = Eigen::VectorXd;
using EigenTriplet = Eigen::Triplet<double>;

struct SymmetricCSCSolver {
  EigenSparseMatrix lower;
  EigenSparseLDLT ldlt;
  std::vector<double> upper_values;
  EigenVectorX rhs, solution, residual, row_sums;
};

SymmetricCSCSolver *EIG_symmetric_csc_solver_new(const int size,
                                                 const int *column_offsets,
                                                 const int *row_indices)
{
  assert(size > 0);
  auto solver = std::make_unique<SymmetricCSCSolver>();
  solver->lower.resize(size, size);
  solver->lower.reserve(column_offsets[size]);
  for (int col = 0; col < size; col++) {
    solver->lower.startVec(col);
    for (int slot = column_offsets[col]; slot < column_offsets[col + 1]; slot++) {
      solver->lower.insertBack(row_indices[slot], col) = 0.0;
    }
  }
  solver->lower.finalize();
  solver->ldlt.analyzePattern(solver->lower);
  solver->upper_values.resize(column_offsets[size]);
  solver->rhs.resize(size);
  solver->solution.resize(size);
  solver->residual.resize(size);
  solver->row_sums.resize(size);
  return solver.release();
}

void EIG_symmetric_csc_solver_delete(SymmetricCSCSolver *solver)
{
  delete solver;
}

void EIG_symmetric_csc_solver_begin_assembly(SymmetricCSCSolver *solver,
                                             double **lower_values,
                                             double **upper_values,
                                             double **rhs)
{
  std::fill_n(solver->lower.valuePtr(), solver->lower.nonZeros(), 0.0);
  std::fill(solver->upper_values.begin(), solver->upper_values.end(), 0.0);
  solver->rhs.setZero();
  *lower_values = solver->lower.valuePtr();
  *upper_values = solver->upper_values.data();
  *rhs = solver->rhs.data();
}

const double *EIG_symmetric_csc_solver_solve(SymmetricCSCSolver *solver)
{
  const EigenSparseMatrix &lower = solver->lower;
  const EigenVectorX &rhs = solver->rhs;
  const auto finite = [](double value) { return std::isfinite(value); };
  if (!std::all_of(lower.valuePtr(), lower.valuePtr() + lower.nonZeros(), finite) ||
      !std::all_of(solver->upper_values.begin(), solver->upper_values.end(), finite) ||
      !rhs.allFinite())
  {
    return nullptr;
  }

  solver->ldlt.factorize(lower);
  if (solver->ldlt.info() != Eigen::Success) {
    return nullptr;
  }
  const EigenVectorX &pivots = solver->ldlt.vectorD();
  const double d_min = pivots.minCoeff();
  const double d_max = pivots.maxCoeff();
  if (!pivots.allFinite() || !(d_max > 0.0 && d_min > 1e-12 * d_max)) {
    return nullptr;
  }

  EigenVectorX &solution = solver->solution;
  solution = solver->ldlt.solve(rhs);
  if (solver->ldlt.info() != Eigen::Success || !solution.allFinite()) {
    return nullptr;
  }

  /* Check the original two-sided matrix. Independently assembled upper entries can differ
   * from their lower counterparts due to rounding. */
  EigenVectorX &residual = solver->residual;
  EigenVectorX &row_sums = solver->row_sums;
  residual = -rhs;
  row_sums.setZero();
  for (int col = 0; col < lower.cols(); col++) {
    for (int slot = lower.outerIndexPtr()[col]; slot < lower.outerIndexPtr()[col + 1]; slot++) {
      const int row = lower.innerIndexPtr()[slot];
      const double lower_value = lower.valuePtr()[slot];
      residual[row] += lower_value * solution[col];
      row_sums[row] += std::abs(lower_value);
      if (row != col) {
        const double upper_value = solver->upper_values[slot];
        residual[col] += upper_value * solution[row];
        row_sums[col] += std::abs(upper_value);
      }
    }
  }
  const double rhs_norm = rhs.lpNorm<Eigen::Infinity>();
  const double matrix_norm = row_sums.maxCoeff();
  const double sol_norm = solution.lpNorm<Eigen::Infinity>();
  const double scale = std::max(rhs_norm, matrix_norm * sol_norm);
  const double res_norm = residual.lpNorm<Eigen::Infinity>();
  if (!residual.allFinite() || !std::isfinite(scale) ||
      (scale == 0.0 ? res_norm > 0.0 : res_norm > 1e-7 * scale))
  {
    return nullptr;
  }
  return solution.data();
}

/* Linear Solver data structure */

struct LinearSolver {
  struct Coeff {
    Coeff()
    {
      index = 0;
      value = 0.0;
    }

    int index;
    double value;
  };

  struct Variable {
    Variable()
    {
      memset(value, 0, sizeof(value));
      locked = false;
      index = 0;
    }

    double value[4];
    bool locked;
    int index;
    std::vector<Coeff> a;
  };

  enum State { STATE_VARIABLES_CONSTRUCT, STATE_MATRIX_CONSTRUCT, STATE_MATRIX_SOLVED };

  LinearSolver(int num_rows_, int num_variables_, int num_rhs_, bool lsq_)
  {
    assert(num_variables_ > 0);
    assert(num_rhs_ <= 4);

    state = STATE_VARIABLES_CONSTRUCT;
    m = 0;
    n = 0;
    sparseLU = nullptr;
    num_variables = num_variables_;
    num_rhs = num_rhs_;
    num_rows = num_rows_;
    least_squares = lsq_;

    variable.resize(num_variables);
  }

  ~LinearSolver()
  {
    delete sparseLU;
  }

  State state;

  int n;
  int m;

  std::vector<EigenTriplet> Mtriplets;
  EigenSparseMatrix M;
  EigenSparseMatrix MtM;
  std::vector<EigenVectorX> b;
  std::vector<EigenVectorX> x;

  EigenSparseLU *sparseLU;
  std::vector<int> outer_indices;
  std::vector<int> inner_indices;
  std::unique_ptr<EigenSparseLDLT> sparseLDLT;

  int num_variables;
  std::vector<Variable> variable;

  int num_rows;
  int num_rhs;

  bool least_squares;
};

LinearSolver *EIG_linear_solver_new(int num_rows, int num_columns, int num_right_hand_sides)
{
  return new LinearSolver(num_rows, num_columns, num_right_hand_sides, false);
}

LinearSolver *EIG_linear_least_squares_solver_new(int num_rows,
                                                  int num_columns,
                                                  int num_right_hand_sides)
{
  return new LinearSolver(num_rows, num_columns, num_right_hand_sides, true);
}

void EIG_linear_solver_delete(LinearSolver *solver)
{
  delete solver;
}

void EIG_linear_solver_reset_matrix(LinearSolver *solver)
{
  assert(!solver->least_squares && solver->num_rows == 0);
  solver->M.setZero();
  solver->Mtriplets.clear();
  for (EigenVectorX &rhs : solver->b) {
    rhs.setZero();
  }
  for (LinearSolver::Variable &variable : solver->variable) {
    variable.a.clear();
  }
  solver->m = 0;
  solver->n = 0;
  solver->state = LinearSolver::STATE_VARIABLES_CONSTRUCT;
}

/* Variables */

void EIG_linear_solver_variable_set(LinearSolver *solver, int rhs, int index, double value)
{
  solver->variable[index].value[rhs] = value;
}

double EIG_linear_solver_variable_get(LinearSolver *solver, int rhs, int index)
{
  return solver->variable[index].value[rhs];
}

void EIG_linear_solver_variable_lock(LinearSolver *solver, int index)
{
  if (!solver->variable[index].locked) {
    assert(solver->state == LinearSolver::STATE_VARIABLES_CONSTRUCT);
    solver->variable[index].locked = true;
  }
}

void EIG_linear_solver_variable_unlock(LinearSolver *solver, int index)
{
  if (solver->variable[index].locked) {
    assert(solver->state == LinearSolver::STATE_VARIABLES_CONSTRUCT);
    solver->variable[index].locked = false;
  }
}

static void linear_solver_variables_to_vector(LinearSolver *solver)
{
  int num_rhs = solver->num_rhs;

  for (int i = 0; i < solver->num_variables; i++) {
    LinearSolver::Variable *v = &solver->variable[i];
    if (!v->locked) {
      for (int j = 0; j < num_rhs; j++) {
        solver->x[j][v->index] = v->value[j];
      }
    }
  }
}

static void linear_solver_vector_to_variables(LinearSolver *solver)
{
  int num_rhs = solver->num_rhs;

  for (int i = 0; i < solver->num_variables; i++) {
    LinearSolver::Variable *v = &solver->variable[i];
    if (!v->locked) {
      for (int j = 0; j < num_rhs; j++) {
        v->value[j] = solver->x[j][v->index];
      }
    }
  }
}

/* Matrix */

static void linear_solver_ensure_matrix_construct(LinearSolver *solver)
{
  /* transition to matrix construction if necessary */
  if (solver->state == LinearSolver::STATE_VARIABLES_CONSTRUCT) {
    int n = 0;

    for (int i = 0; i < solver->num_variables; i++) {
      if (solver->variable[i].locked) {
        solver->variable[i].index = ~0;
      }
      else {
        solver->variable[i].index = n++;
      }
    }

    int m = (solver->num_rows == 0) ? n : solver->num_rows;

    solver->m = m;
    solver->n = n;

    assert(solver->least_squares || m == n);

    /* reserve reasonable estimate */
    solver->Mtriplets.clear();
    solver->Mtriplets.reserve(std::max(m, n) * 3);

    solver->b.resize(solver->num_rhs);
    solver->x.resize(solver->num_rhs);

    for (int i = 0; i < solver->num_rhs; i++) {
      solver->b[i].setZero(m);
      solver->x[i].setZero(n);
    }

    linear_solver_variables_to_vector(solver);

    solver->state = LinearSolver::STATE_MATRIX_CONSTRUCT;
  }
}

void EIG_linear_solver_matrix_add(LinearSolver *solver, int row, int col, double value)
{
  if (solver->state == LinearSolver::STATE_MATRIX_SOLVED) {
    return;
  }

  linear_solver_ensure_matrix_construct(solver);

  if (!solver->least_squares && solver->variable[row].locked) {
    ;
  }
  else if (solver->variable[col].locked) {
    if (!solver->least_squares) {
      row = solver->variable[row].index;
    }

    LinearSolver::Coeff coeff;
    coeff.index = row;
    coeff.value = value;
    solver->variable[col].a.push_back(coeff);
  }
  else {
    if (!solver->least_squares) {
      row = solver->variable[row].index;
    }
    col = solver->variable[col].index;

    /* direct insert into matrix is too slow, so use triplets */
    EigenTriplet triplet(row, col, value);
    solver->Mtriplets.push_back(triplet);
  }
}

/* Right hand side */

void EIG_linear_solver_right_hand_side_add(LinearSolver *solver, int rhs, int index, double value)
{
  linear_solver_ensure_matrix_construct(solver);

  if (solver->least_squares) {
    solver->b[rhs][index] += value;
  }
  else if (!solver->variable[index].locked) {
    index = solver->variable[index].index;
    solver->b[rhs][index] += value;
  }
}

/* Solve */

static bool linear_solver_factorize_lu(LinearSolver *solver, const EigenSparseMatrix &matrix)
{
  if (!solver->sparseLU) {
    solver->sparseLU = new EigenSparseLU();
  }

  if (solver->least_squares || solver->num_rows != 0) {
    solver->sparseLU->compute(matrix);
  }
  else {
    const int *outer = matrix.outerIndexPtr();
    const int *inner = matrix.innerIndexPtr();
    auto &outer_indices = solver->outer_indices;
    auto &inner_indices = solver->inner_indices;
    if (outer_indices.size() != size_t(matrix.outerSize() + 1) ||
        inner_indices.size() != size_t(matrix.nonZeros()) ||
        !std::equal(outer_indices.begin(), outer_indices.end(), outer) ||
        !std::equal(inner_indices.begin(), inner_indices.end(), inner))
    {
      solver->sparseLU->analyzePattern(matrix);
      outer_indices.assign(outer, outer + matrix.outerSize() + 1);
      inner_indices.clear();
      if (matrix.nonZeros() != 0) {
        inner_indices.assign(inner, inner + matrix.nonZeros());
      }
    }
    solver->sparseLU->factorize(matrix);
  }
  return solver->sparseLU->info() == Eigen::Success;
}

static bool linear_solver_factorize_ldlt(LinearSolver *solver)
{
  /* LSCM is the only user of the least-squares constructor. Keep the general
   * solver used by ABF and other callers on LU. */
  auto ldlt = std::make_unique<EigenSparseLDLT>();
  ldlt->compute(solver->MtM);
  if (ldlt->info() != Eigen::Success) {
    return false;
  }
  const EigenVectorX &pivots = ldlt->vectorD();
  const double epsilon = std::numeric_limits<double>::epsilon() * solver->n * pivots.maxCoeff();
  if (!pivots.allFinite() || !(pivots.minCoeff() > std::max(0.0, epsilon))) {
    return false;
  }

  solver->sparseLDLT = std::move(ldlt);
  return true;
}

static bool linear_solver_solve_least_squares(LinearSolver *solver, const int rhs)
{
  const EigenVectorX Mtb = solver->M.transpose() * solver->b[rhs];
  EigenVectorX &x = solver->x[rhs];
  if (solver->sparseLDLT) {
    x = solver->sparseLDLT->solve(Mtb);
    if (solver->sparseLDLT->info() == Eigen::Success && x.allFinite()) {
      const EigenVectorX residual = solver->MtM * x - Mtb;
      const double rhs_norm = Mtb.stableNorm();
      const double residual_norm = residual.stableNorm();
      if (std::isfinite(rhs_norm) && residual_norm <= 1e-10 * rhs_norm) {
        return true;
      }
    }

    /* Discard the LDLT factors before allocating the LU workspace. Keep LU
     * for subsequent solves of this chart during Live Unwrap. */
    solver->sparseLDLT.reset();
    if (!linear_solver_factorize_lu(solver, solver->MtM)) {
      return false;
    }
  }
  x = solver->sparseLU->solve(Mtb);
  return solver->sparseLU->info() == Eigen::Success;
}

bool EIG_linear_solver_solve(LinearSolver *solver)
{
  /* nothing to solve, perhaps all variables were locked */
  if (solver->m == 0 || solver->n == 0) {
    return true;
  }

  bool result = true;

  assert(solver->state != LinearSolver::STATE_VARIABLES_CONSTRUCT);

  if (solver->state == LinearSolver::STATE_MATRIX_CONSTRUCT) {
    /* create matrix from triplets */
    solver->M.resize(solver->m, solver->n);
    solver->M.setFromTriplets(solver->Mtriplets.begin(), solver->Mtriplets.end());
    solver->Mtriplets.clear();

    /* create least squares matrix */
    if (solver->least_squares) {
      solver->MtM = solver->M.transpose() * solver->M;
    }

    /* convert M to compressed column format */
    EigenSparseMatrix &M = (solver->least_squares) ? solver->MtM : solver->M;
    M.makeCompressed();

    result = (solver->least_squares && linear_solver_factorize_ldlt(solver)) ||
             linear_solver_factorize_lu(solver, M);

    solver->state = LinearSolver::STATE_MATRIX_SOLVED;
  }
  else if (solver->sparseLU) {
    result = solver->sparseLU->info() == Eigen::Success;
  }

  if (result) {
    /* solve for each right hand side */
    for (int rhs = 0; rhs < solver->num_rhs; rhs++) {
      /* modify for locked variables */
      EigenVectorX &b = solver->b[rhs];

      for (int i = 0; i < solver->num_variables; i++) {
        LinearSolver::Variable *variable = &solver->variable[i];

        if (variable->locked) {
          std::vector<LinearSolver::Coeff> &a = variable->a;

          for (int j = 0; j < a.size(); j++) {
            b[a[j].index] -= a[j].value * variable->value[rhs];
          }
        }
      }

      /* solve */
      if (solver->least_squares) {
        if (!linear_solver_solve_least_squares(solver, rhs)) {
          result = false;
          break;
        }
      }
      else {
        solver->x[rhs] = solver->sparseLU->solve(b);
        if (solver->sparseLU->info() != Eigen::Success) {
          result = false;
        }
      }
    }

    if (result) {
      linear_solver_vector_to_variables(solver);
    }
  }

  /* clear for next solve */
  for (int rhs = 0; rhs < solver->num_rhs; rhs++) {
    solver->b[rhs].setZero(solver->m);
  }

  return result;
}

/* Debugging */

void EIG_linear_solver_print_matrix(LinearSolver *solver)
{
  std::cout << "A:" << solver->M << std::endl;

  for (int rhs = 0; rhs < solver->num_rhs; rhs++) {
    std::cout << "b " << rhs << ":" << solver->b[rhs] << std::endl;
  }

  if (solver->MtM.rows() && solver->MtM.cols()) {
    std::cout << "AtA:" << solver->MtM << std::endl;
  }
}
