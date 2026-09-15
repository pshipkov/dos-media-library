
// This implementation targets hardware platforms lacking strong FPUs (8087,
// 80287, 80387, 486DX). The following optimization strategies are applied:
//
// 1. FPU division elimination - division is much slower than multiplication
//    on 387/486 FPUs.
//    - solution: precompute grid metrics at initialization and solver
//                reciprocals outside the inner loops
//    - applied in: cfd_initialize(), _linear_solve(), _project()
//
// 2. Cache-friendly memory access (row-major order) - column-major iteration
//    causes cache thrashing (stride = nx).
//    - solution: swap loop order to j-outer, i-inner (unit stride access)
//                speedup on large grids due to spatial locality
//    - applied in: _linear_solve(), _advect(), _project()
//
// 3. Pointer arithmetic vs array indexing - IX(state,x,y) = x + y*nx requires
//    multiply per element.
//    - solution: precompute row base pointer, then increment
//                eliminates inner-loop multiplications entirely
//    - applied in: _linear_solve(), _advect(), _project()
//
// 4. Loop unrolling (2x) - loop overhead (increment, compare, branch)
//    dominates.
//    - solution: process 2 elements per iteration, handle odd remainder
//                speedup by reducing branch mispredictions
//    - applied in: _linear_solve() Gauss-Seidel inner loop
//
// 5. Single-block memory allocation - multiple malloc() calls fragment
//    16-bit heap.
//    - solution: allocate one pool, partition into 8 arrays
//                faster allocation, better locality, simpler cleanup
//    - applied in: cfd_initialize(), cfd_deinitialize()
//
// 6. Loop fusion - loops for related operations waste bandwidth.
//    - solution: combine gravity + source addition into single pass
//                data loaded once, operated on, written back
//    - applied in: _velocity_step(), _density_step()
//
// 7. Float constant caching - FPU loads 0.5f from memory each time.
//    - solution: cache constants in local variables
//                register reuse avoids memory round-trips
//    - applied in: _advect(), _project(), cfd_step()
//
// 8. Branchless boundary conditions - conditional sign (b==1 ? -1 : 1)
//    causes branch stalls.
//    - solution: precompute sign multipliers, apply unconditionally
//                eliminates branch misprediction penalty
//    - applied in: _handle_boundary()

#include <stdlib.h>
#include <limits.h>
#include <string.h>

#include "cfd.h"

// 2D grid indexing macro - used only in non-critical paths (public API).
// Inner loops use precomputed pointers instead (see optimization #3).
#define IX(state, x, y) ((x) + (y) * (state)->nx)

// internal state
struct cfd_state_t {
    // configuration (copied from user config)
    int nx, ny;             // grid dimensions
    long size;              // total cells (long for >180x180 grids)
    unsigned int array_bytes; // validated byte count for each float array
    int boundary;           // boundary condition flag
    int iterations;         // Gauss-Seidel iteration count
    float diffusion;        // density diffusion coefficient
    float viscosity;        // velocity diffusion (viscosity)
    float dissipation;      // per-frame field decay (0-1)
    float deltaTime;        // simulation timestep
    float gravity;          // buoyancy strength

    // optimization #1: precomputed grid metrics (FPU work elimination)
    float grid_x_sq;        // (nx - 2)^2 - horizontal Laplacian weight
    float grid_y_sq;        // (ny - 2)^2 - vertical Laplacian weight
    float pressure_c;       // 2 * (grid_x_sq + grid_y_sq)
    float half_grid_x;      // 0.5f * (nx - 2) - horizontal pressure gradient
    float half_grid_y;      // 0.5f * (ny - 2) - vertical pressure gradient

    // velocity field
    float *vel_u;           // horizontal velocity
    float *vel_v;           // vertical velocity
    float *vel_u_prev;      // previous/source horizontal velocity
    float *vel_v_prev;      // previous/source vertical velocity

    // scalar field
    float *dens;            // current density
    float *dens_prev;       // previous/source density

    // temporary buffers for pressure projection
    float *pres;            // pressure field
    float *vel_div;         // velocity divergence

    // optimization #5: single allocation pool
    float *pool;
};


// boundary conditions
static void _handle_boundary(cfd_state_t *state, int b, float *x) {
    int i;
    int nx = state->nx;
    int ny = state->ny;
    float half = 0.5f;
    float sign_v = (b == 2) ? -1.0f : 1.0f; // vertical edges sign
    float sign_h = (b == 1) ? -1.0f : 1.0f; // horizontal edges sign
    int row_top = (ny - 1) * nx;   // top row offset
    int row_inner = (ny - 2) * nx; // second-from-top row offset

    if (!state->boundary) return;

    // horizontal edges (top and bottom walls)
    for (i = 1; i < nx - 1; i++) {
        x[i]           = sign_v * x[i + nx];        // bottom edge
        x[i + row_top] = sign_v * x[i + row_inner]; // top edge
    }

    // vertical edges (left and right walls)
    for (i = 1; i < ny - 1; i++) {
        int row = i * nx;
        x[row]          = sign_h * x[row + 1];      // left edge
        x[row + nx - 1] = sign_h * x[row + nx - 2]; // right edge
    }

    // corner cells: average of two adjacent edge cells
    x[0]                    = half * (x[1] + x[nx]);
    x[nx - 1]               = half * (x[nx - 2] + x[2 * nx - 1]);
    x[row_top]              = half * (x[row_top + 1] + x[row_inner]);
    x[row_top + nx - 1]     = half * (x[row_top + nx - 2] + x[row_inner + nx - 1]);
}

// Gauss-Seidel iterative solver
static void _linear_solve(cfd_state_t *state, int b, float *x, float *x0,
                          float a_x, float a_y, float c) {
    int k, j, i;
    int nx = state->nx;
    int ny = state->ny;
    int inner_width = nx - 2; // cells to process per row (exclude boundaries)

    float inv_c = 1.0f / c;
    float *xp, *x0p, *xrow_m1, *xrow_p1;
    int row_base;

    for (k = 0; k < state->iterations; k++) {
        for (j = 1; j < ny - 1; j++) {
            // compute row base offset once per row
            row_base = j * nx;
            xp       = x  + row_base + 1;      // current row, current solution
            x0p      = x0 + row_base + 1;      // current row, RHS
            xrow_m1  = x  + row_base - nx + 1; // row above (j-1)
            xrow_p1  = x  + row_base + nx + 1; // row below (j+1)

            // 2x unrolled loop; cover even pairs fully
            for (i = 0; i + 1 < inner_width; i += 2) {
                // first cell of pair
                xp[0] = (x0p[0] + a_x * (xp[-1] + xp[1]) +
                    a_y * (xrow_m1[0] + xrow_p1[0])) * inv_c;

                // second cell uses updated xp[0] (Gauss-Seidel immediate update)
                xp[1] = (x0p[1] + a_x * (xp[0] + xp[2]) +
                    a_y * (xrow_m1[1] + xrow_p1[1])) * inv_c;

                // pointer increment instead of index recalc
                xp += 2; x0p += 2; xrow_m1 += 2; xrow_p1 += 2;
            }

            // handle odd remainder (if inner_width is odd)
            if (i < inner_width) {
                *xp = (*x0p + a_x * (*(xp - 1) + *(xp + 1)) +
                    a_y * (*xrow_m1 + *xrow_p1)) * inv_c;
            }
        }
        _handle_boundary(state, b, x);
    }
}

// Diffusion step (implicit method for unconditional stability).
// Solves the heat equation: dx/dt = diff * laplacian(x).
static void _diffuse(cfd_state_t *state, int b, float *x, float *x0, float diff) {
    float a_x = state->deltaTime * diff * state->grid_x_sq;
    float a_y = state->deltaTime * diff * state->grid_y_sq;
    _linear_solve(state, b, x, x0, a_x, a_y,
                  1.0f + 2.0f * (a_x + a_y));
}

// Semi-Lagrangian advection (implicit method for unconditional stability).
// Transports density/velocity through the velocity field by tracing
// backward in time.
static void _advect(cfd_state_t *state, int b, float *d, float *d0, float *u, float *v) {
    int i, j, i0, j0, i1, j1;
    float x, y, s0, t0, s1, t1;
    int nx = state->nx;
    int ny = state->ny;
    float dt0x = state->deltaTime * (nx - 2); // backtrack scale factor X
    float dt0y = state->deltaTime * (ny - 2); // backtrack scale factor Y

    // cache float constants to avoid repeated FPU loads
    float half = 0.5f;                   // clamp lower bound
    float one = 1.0f;                    // interpolation weight calc
    float limit_hi_x = (float)nx - 1.5f; // clamp upper bound X
    float limit_hi_y = (float)ny - 1.5f; // clamp upper bound Y

    // pointer variables for row-based access
    float *dp, *up, *vp;
    int row_base;

    // j-outer loop for row-major memory access
    for (j = 1; j < ny - 1; j++) {
        // compute row base once per row
        row_base = j * nx;
        dp = d + row_base + 1; // destination density
        up = u + row_base + 1; // velocity-x at this cell
        vp = v + row_base + 1; // velocity-y at this cell

        for (i = 1; i < nx - 1; i++) {
            // trace particle backward along velocity field
            x = (float)i - dt0x * (*up);
            y = (float)j - dt0y * (*vp);

            // clamp to valid grid range [0.5, n-1.5]
            if (x < half) x = half;
            if (x > limit_hi_x) x = limit_hi_x;
            i0 = (int)x;
            i1 = i0 + 1;

            if (y < half) y = half;
            if (y > limit_hi_y) y = limit_hi_y;
            j0 = (int)y;
            j1 = j0 + 1;

            // bilinear interpolation weights
            s1 = x - (float)i0;
            s0 = one - s1;
            t1 = y - (float)j0;
            t0 = one - t1;

            // hoist row bases to cut address multiplications
            {
                int row0 = j0 * nx;
                int row1 = row0 + nx; // row1 = (j0+1)*nx = j0*nx + nx
                *dp = s0 * (t0 * d0[row0 + i0] + t1 * d0[row1 + i0]) +
                      s1 * (t0 * d0[row0 + i1] + t1 * d0[row1 + i1]);
            }

            // pointer increment
            dp++; up++; vp++;
        }
    }
    _handle_boundary(state, b, d);
}

// Mass conservation (pressure projection).
// Enforces incompressibility (div(velocity) = 0) by:
// - computing velocity divergence
// - solving Poisson equation for pressure
// - subtracting pressure gradient from velocity
static void _project(cfd_state_t *state, float *u, float *v, float *p, float *div) {
    int i, j;
    int nx = state->nx;
    int ny = state->ny;

    // use physical central-difference scales
    float half_grid_x = state->half_grid_x;
    float half_grid_y = state->half_grid_y;

    // pointer variables for stencil access
    float *divp, *pp, *up, *vp;
    float *up_row, *vp_row;
    int row_base;

    // compute divergence and zero pressure

    // j-outer loop for row-major access
    for (j = 1; j < ny - 1; j++) {
        // compute row base once
        row_base = j * nx;
        divp = div + row_base + 1;
        pp   = p   + row_base + 1;
        up   = u   + row_base + 1;
        vp   = v   + row_base + 1;

        for (i = 1; i < nx - 1; i++) {
            // central difference for divergence
            *divp = -half_grid_x * (*(up + 1) - *(up - 1)) -
                     half_grid_y * (*(vp + nx) - *(vp - nx));
            *pp = 0.0f; // initial pressure guess

            // pointer increment
            divp++; pp++; up++; vp++;
        }
    }
    _handle_boundary(state, 0, div);
    _handle_boundary(state, 0, p);

    // Gauss-Seidel solve for the anisotropic pressure Poisson equation
    _linear_solve(state, 0, p, div,
                  state->grid_x_sq, state->grid_y_sq, state->pressure_c);

    // subtract pressure gradient from velocity
    for (j = 1; j < ny - 1; j++) { // j-outer loop
        // row pointers
        row_base = j * nx;
        up_row  = u + row_base + 1;
        vp_row  = v + row_base + 1;
        pp      = p + row_base + 1;

        for (i = 1; i < nx - 1; i++) {
            *up_row -= half_grid_x * (*(pp + 1) - *(pp - 1));
            *vp_row -= half_grid_y * (*(pp + nx) - *(pp - nx));

            // pointer increment
            up_row++; vp_row++; pp++;
        }
    }
    _handle_boundary(state, 1, u);
    _handle_boundary(state, 2, v);
}

// velocity simulation step
// - apply gravity (density-weighted buoyancy)
// - add external velocity sources
// - diffuse (viscosity)
// - project (enforce incompressibility)
// - advect (self-transport)
// - project again (maintain incompressibility after advection)
static void _velocity_step(cfd_state_t *state) {
    long i;

    // cache frequently accessed values to avoid struct dereferences
    long size = state->size;
    float deltaTime = state->deltaTime;
    float gravity_dt = state->gravity * deltaTime; // precompute once

    // cache array pointers for inner loop
    float *vel_u = state->vel_u;
    float *vel_v = state->vel_v;
    float *vel_u_prev = state->vel_u_prev;
    float *vel_v_prev = state->vel_v_prev;
    float *dens = state->dens;

    // fused loop: gravity (buoyancy) + velocity sources
    for (i = 0; i < size; i++) {
        vel_v_prev[i] += gravity_dt * dens[i]; // buoyancy force
        vel_u[i] += deltaTime * vel_u_prev[i]; // horizontal source
        vel_v[i] += deltaTime * vel_v_prev[i]; // vertical source
    }

    // diffuse velocity (viscosity)
    _diffuse(state, 1, state->vel_u_prev, state->vel_u, state->viscosity);
    _diffuse(state, 2, state->vel_v_prev, state->vel_v, state->viscosity);

    // first projection: ensure incompressibility after diffusion
    _project(state, state->vel_u_prev, state->vel_v_prev, state->pres, state->vel_div);

    // advect velocity through itself (self-advection)
    _advect(state, 1, state->vel_u, state->vel_u_prev, state->vel_u_prev, state->vel_v_prev);
    _advect(state, 2, state->vel_v, state->vel_v_prev, state->vel_u_prev, state->vel_v_prev);

    // second projection: ensure incompressibility after advection
    _project(state, state->vel_u, state->vel_v, state->pres, state->vel_div);
}

// density simulation step
// - add external density sources
// - diffuse (spread out)
// - advect (transport by velocity field)
static void _density_step(cfd_state_t *state) {
    long i;

    // cache loop bounds and pointers
    long size = state->size;
    float deltaTime = state->deltaTime;
    float *dens = state->dens;
    float *dens_prev = state->dens_prev;

    // inlined source addition
    for (i = 0; i < size; i++) {
        dens[i] += deltaTime * dens_prev[i];
    }

    // diffuse density (spread/blur)
    _diffuse(state, 0, state->dens_prev, state->dens, state->diffusion);

    // advect density through velocity field
    _advect(state, 0, state->dens, state->dens_prev, state->vel_u, state->vel_v);
}


void cfd_get_default_config(cfd_config_t *config) {
    config->nx = 40;
    config->ny = 25;
    config->boundary = 0;
    config->iterations = 20;
    config->diffusion = 0.0001f;
    config->viscosity = 0.0001f;
    config->dissipation = 0.9f;
    config->dt = 0.15f;
    config->gravity = -9.81f;
}

cfd_state_t *cfd_initialize(const cfd_config_t *config) {
    cfd_state_t *state;
    int nx, ny;
    float grid_x, grid_y;

    if (!config) return NULL;

    nx = config->nx;
    ny = config->ny;
    if (nx < 3 || ny < 3) {
        return NULL;
    }

    state = (cfd_state_t *)malloc(sizeof(cfd_state_t));
    if (!state) return NULL;
    memset(state, 0, sizeof(*state));

    // copy configuration with validation
    state->nx = nx;
    state->ny = ny;

    state->size = (long)nx * (long)ny;

    state->boundary = config->boundary ? 1 : 0;
    state->iterations = (config->iterations > 0) ? config->iterations : 1;
    state->diffusion = (config->diffusion > 0.0f) ? config->diffusion : 0.0f;
    state->viscosity = (config->viscosity > 0.0f) ? config->viscosity : 0.0f;
    if (config->dissipation < 0.0f) state->dissipation = 0.0f;
    else if (config->dissipation > 1.0f) state->dissipation = 1.0f;
    else state->dissipation = config->dissipation;
    state->deltaTime = (config->dt > 0.0f) ? config->dt : 0.0f;
    state->gravity = config->gravity;

    // recompute rectangular-grid finite-difference coefficients
    grid_x = (float)(nx - 2);
    grid_y = (float)(ny - 2);
    state->grid_x_sq = grid_x * grid_x;
    state->grid_y_sq = grid_y * grid_y;
    state->pressure_c = 2.0f * (state->grid_x_sq + state->grid_y_sq);
    state->half_grid_x = 0.5f * grid_x;
    state->half_grid_y = 0.5f * grid_y;

    // Allocate buffers.
    // Turbo C / 16-bit: size_t is typically 16-bit, so a single allocation
    // cannot exceed 64 KB. Use a single pool when it fits; otherwise
    // fall back to per-array allocations (each must still fit in 64 KB).
    state->pool = NULL;
    {
        unsigned long bytes_per_array = (unsigned long)state->size * (unsigned long)sizeof(float);
        unsigned long total_bytes = bytes_per_array * 8UL;

        if (bytes_per_array == 0UL) {
            cfd_deinitialize(state);
            return NULL;
        }

        // Each of the eight float arrays must fit a 16-bit size_t (<= 64 KB),
        // which caps the grid at ~16K cells (e.g. 160x100). Larger grids such
        // as 320x200 (256 KB per array) are rejected here by design.
        if (bytes_per_array > (unsigned long)UINT_MAX) {
            cfd_deinitialize(state);
            return NULL;
        }

        state->array_bytes = (unsigned int)bytes_per_array;

        if (total_bytes <= (unsigned long)UINT_MAX) {
            state->pool = (float *)malloc((size_t)total_bytes);
            if (!state->pool) {
                cfd_deinitialize(state);
                return NULL;
            }

            // partition the pool
            state->vel_u      = state->pool;
            state->vel_v      = state->pool + state->size;
            state->vel_u_prev = state->pool + state->size * 2L;
            state->vel_v_prev = state->pool + state->size * 3L;
            state->dens      = state->pool + state->size * 4L;
            state->dens_prev = state->pool + state->size * 5L;
            state->pres      = state->pool + state->size * 6L;
            state->vel_div   = state->pool + state->size * 7L;

            // zero all arrays
            memset(state->pool, 0, (size_t)total_bytes);
        } else {
            // per-array allocations (each must fit into size_t)
            state->vel_u      = (float *)malloc((size_t)bytes_per_array);
            state->vel_v      = (float *)malloc((size_t)bytes_per_array);
            state->vel_u_prev = (float *)malloc((size_t)bytes_per_array);
            state->vel_v_prev = (float *)malloc((size_t)bytes_per_array);
            state->dens      = (float *)malloc((size_t)bytes_per_array);
            state->dens_prev = (float *)malloc((size_t)bytes_per_array);
            state->pres      = (float *)malloc((size_t)bytes_per_array);
            state->vel_div   = (float *)malloc((size_t)bytes_per_array);

            if (!state->vel_u || !state->vel_v || !state->vel_u_prev || !state->vel_v_prev ||
                !state->dens || !state->dens_prev || !state->pres || !state->vel_div) {
                cfd_deinitialize(state);
                return NULL;
            }

            // zero all arrays (important when boundary handling is disabled)
            memset(state->vel_u, 0, (size_t)bytes_per_array);
            memset(state->vel_v, 0, (size_t)bytes_per_array);
            memset(state->vel_u_prev, 0, (size_t)bytes_per_array);
            memset(state->vel_v_prev, 0, (size_t)bytes_per_array);
            memset(state->dens, 0, (size_t)bytes_per_array);
            memset(state->dens_prev, 0, (size_t)bytes_per_array);
            memset(state->pres, 0, (size_t)bytes_per_array);
            memset(state->vel_div, 0, (size_t)bytes_per_array);
        }
    }

    return state;
}

void cfd_deinitialize(cfd_state_t *state) {
    if (!state) return;

    if (state->pool) {
        free(state->pool);
    } else {
        if (state->vel_u) free(state->vel_u);
        if (state->vel_v) free(state->vel_v);
        if (state->vel_u_prev) free(state->vel_u_prev);
        if (state->vel_v_prev) free(state->vel_v_prev);
        if (state->dens) free(state->dens);
        if (state->dens_prev) free(state->dens_prev);
        if (state->pres) free(state->pres);
        if (state->vel_div) free(state->vel_div);
    }
    free(state);
}

void cfd_step(cfd_state_t *state) {
    long i, size;
    float d;
    float *vel_u, *vel_v, *dens;

    // cache float constants to avoid repeated memory loads in comparison and loop
    float zero = 0.0f;
    float one = 1.0f;

    if (!state) return;

    // run velocity and density simulation steps
    _velocity_step(state);
    _density_step(state);

    // apply dissipation once per step (not per Gauss-Seidel iteration)
    d = state->dissipation;
    if (d >= zero && d < one) {
        size = state->size;
        vel_u = state->vel_u;   // cache pointer
        vel_v = state->vel_v;   // cache pointer
        dens = state->dens;     // cache pointer
        for (i = 0; i < size; i++) {
            vel_u[i] *= d;
            vel_v[i] *= d;
            dens[i] *= d;
        }
    }
}

void cfd_clear_sources(cfd_state_t *state) {
    if (!state) return;
    memset(state->vel_u_prev, 0, state->array_bytes);
    memset(state->vel_v_prev, 0, state->array_bytes);
    memset(state->dens_prev, 0, state->array_bytes);
}

void cfd_add_density(cfd_state_t *state, int x, int y, float amount) {
    if (!state) return;
    if (x >= 0 && x < state->nx && y >= 0 && y < state->ny) {
        state->dens_prev[IX(state, x, y)] += amount;
    }
}

void cfd_add_velocity(cfd_state_t *state, int x, int y, float vx, float vy) {
    if (!state) return;
    if (x >= 0 && x < state->nx && y >= 0 && y < state->ny) {
        state->vel_u_prev[IX(state, x, y)] += vx;
        state->vel_v_prev[IX(state, x, y)] += vy;
    }
}

float *cfd_get_density(cfd_state_t *state) {
    if (!state) return NULL;
    return state->dens;
}

int cfd_get_num_cells_x(cfd_state_t *state) {
    if (!state) return 0;
    return state->nx;
}

int cfd_get_num_cells_y(cfd_state_t *state) {
    if (!state) return 0;
    return state->ny;
}
