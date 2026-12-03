/* SPDX-FileCopyrightText: 2004 Bruno Levy
 * SPDX-FileCopyrightText: 2005-2015 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup intern_eigen
 * Sparse linear solver.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Solvers for Ax = b and AtAx = Atb */

struct LinearSolver;

LinearSolver *EIG_linear_solver_new(int num_rows, int num_columns, int num_right_hand_sides);

LinearSolver *EIG_linear_least_squares_solver_new(int num_rows,
                                                  int num_columns,
                                                  int num_right_hand_sides);

void EIG_linear_solver_delete(LinearSolver *solver);

/**
 * Clear the matrix and right-hand sides of a square solver created with zero rows.
 * Retain the symbolic factorization for reuse if the next matrix has the same sparsity pattern.
 */
void EIG_linear_solver_reset_matrix(LinearSolver *context);

/* Variables (x). Any locking must be done before matrix construction. */

void EIG_linear_solver_variable_set(LinearSolver *solver, int rhs, int index, double value);
double EIG_linear_solver_variable_get(LinearSolver *solver, int rhs, int index);
void EIG_linear_solver_variable_lock(LinearSolver *solver, int index);
void EIG_linear_solver_variable_unlock(LinearSolver *solver, int index);

/* Matrix (A) and right hand side (b) */

void EIG_linear_solver_matrix_add(LinearSolver *solver, int row, int col, double value);
void EIG_linear_solver_right_hand_side_add(LinearSolver *solver, int rhs, int index, double value);

/* Solve. Repeated solves are supported, by changing b between solves. */

bool EIG_linear_solver_solve(LinearSolver *solver);

/* Debugging */

void EIG_linear_solver_print_matrix(LinearSolver *solver);

struct SymmetricCSCSolver;

/**
 * Analyze a fixed, sorted lower-triangular CSC pattern for a positive definite solve.
 * The solver copies the pattern. Size must be positive.
 */
SymmetricCSCSolver *EIG_symmetric_csc_solver_new(int size,
                                                 const int *column_offsets,
                                                 const int *row_indices);
void EIG_symmetric_csc_solver_delete(SymmetricCSCSolver *solver);

/**
 * Clear and expose the numeric buffers. For the residual check, each original upper-triangle
 * coefficient uses the CSC slot of its transpose in upper_values. Diagonal entries use
 * lower_values only.
 */
void EIG_symmetric_csc_solver_begin_assembly(SymmetricCSCSolver *solver,
                                             double **lower_values,
                                             double **upper_values,
                                             double **rhs);

/** Return a solver-owned solution, or nullptr if factorization or validation fails. */
const double *EIG_symmetric_csc_solver_solve(SymmetricCSCSolver *solver);

#ifdef __cplusplus
}
#endif
