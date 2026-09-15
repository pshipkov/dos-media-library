// 2D fluid dynamics simulation library for 16-bit DOS mode.
// Implements Navier-Stokes incompressible solver based on
// Jos Stam's "Stable Fluids" paper.
//
// Features:
//   - Gauss-Seidel iterative solver
//   - Semi-Lagrangian advection
//   - configurable viscosity, diffusion, dissipation
//   - optional boundary handling
//   - gravity with density-proportional buoyancy
//
// Usage:
//   cfd_config_t config;
//   cfd_state_t *state;
//
//   cfd_get_default_config(&config);
//   config.nx = 80;
//   config.ny = 50;
//
//   state = cfd_initialize(&config);
//   while (running) {
//       cfd_clear_sources(state);
//       cfd_add_density(state, x, y, amount);
//       cfd_step(state);
//       float *density = cfd_get_density(state);
//       // render density grid
//   }
//   cfd_deinitialize(state);
//
// Contracts:
// - cfd_state_t is opaque, caller owns the returned handle and frees
//   it with cfd_deinitialize().
// - Grid coordinates are simulation-cell indices, not screen pixels.
// - Getter pointers alias live internal buffers and remain owned by
//   the library.
// - This API primarily reports failure through NULL/return-value
//   conventions rather than CMN globals.

#ifndef CFD_H
#define CFD_H

// configuration structure
typedef struct {
    int nx;              // grid width (default: 40)
    int ny;              // grid height (default: 25)
    int boundary;        // boundary handling: 0=none, 1=walls (default: 0)
    int iterations;      // solver iterations (default: 20)
    float diffusion;     // diffusion coefficient (default: 0.0001)
    float viscosity;     // viscosity coefficient (default: 0.0001)
    float dissipation;   // energy dissipation 0-1 (default: 0.9)
    float dt;            // time step (default: 0.15)
    float gravity;       // gravity strength (default: -9.81)
} cfd_config_t;

// opaque state handle
typedef struct cfd_state_t cfd_state_t;

// fill configuration structure with default values
//
// parameters:
//   config: pointer to configuration structure to initialize
void cfd_get_default_config(cfd_config_t *config);

// initialize fluid simulation state and allocate internal buffers
//
// parameters:
//   config: pointer to configuration structure with simulation parameters
//
// returns: pointer to opaque state handle, or NULL on failure (out of memory)
cfd_state_t *cfd_initialize(const cfd_config_t *config);

// free all allocated resources and invalidate state handle
//
// parameters:
//   state: pointer to state handle returned by cfd_initialize()
void cfd_deinitialize(cfd_state_t *state);

// advance simulation by one time step - performs velocity diffusion,
// advection, projection, and density transport
//
// parameters:
//   state: pointer to state handle
void cfd_step(cfd_state_t *state);

// clear all source terms (velocity and density)
// call this before adding new sources each frame to prevent accumulation
//
// parameters:
//   state: pointer to state handle
void cfd_clear_sources(cfd_state_t *state);

// add density at grid position
// density values are additive - multiple calls accumulate
//
// parameters:
//   state: pointer to state handle
//   x: horizontal grid coordinate (0 to nx-1)
//   y: vertical grid coordinate (0 to ny-1)
//   amount: density to add (typical range: 0-100)
void cfd_add_density(cfd_state_t *state, int x, int y, float amount);

// add velocity at grid position
// velocity values are additive - multiple calls accumulate
//
// parameters:
//   state: pointer to state handle
//   x: horizontal grid coordinate (0 to nx-1)
//   y: vertical grid coordinate (0 to ny-1)
//   vx: horizontal velocity component to add
//   vy: vertical velocity component to add
void cfd_add_velocity(cfd_state_t *state, int x, int y, float vx, float vy);

// get pointer to density array for rendering
// array is row-major with size nx * ny
//
// parameters:
//   state: pointer to state handle
//
// returns: pointer to float array indexed as [x + y * nx]
//          values typically range from 0.0 (empty) to 1.0+ (dense)
float *cfd_get_density(cfd_state_t *state);

// get grid width
//
// parameters:
//   state: pointer to state handle
//
// returns: grid width in cells (nx from configuration)
int cfd_get_num_cells_x(cfd_state_t *state);

// get grid height
//
// parameters:
//   state: pointer to state handle
//
// returns: grid height in cells (ny from configuration)
int cfd_get_num_cells_y(cfd_state_t *state);

#endif
