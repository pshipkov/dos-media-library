// 2D Point-Based Dynamics (PBD) physics simulation library for 16-bit DOS mode

// Features:
// - 2D translation only (no angular state or torque)
// - semi-implicit Euler integration
// - iterative impulse-based resolution with friction + restitution
// - circle + axis-aligned rectangle colliders
// - compact pools (64 bodies / 64 colliders by default) that fit in DOS RAM
// - optional collision callbacks for begin/end/static-overlap events
//
// Pipeline overview (see pbd_step):
// - velocities/positions integration with semi-implicit Euler
// - contact list via brute-force pair checking
// - sweep contacts with velocity impulses and direct overlap correction
// - fire optional callbacks when collision pairs start/end/overlap
//
// IMPORTANT: Coordinates in screen space (positive Y is down).
//
// Usage:
//    pbd_config_t config;
//    pbd_state_t *state;
//    pbd_get_default_config(&config);
//    config.max_bodies = 32;
//    config.gravity.y = 200.0f;
//    state = pbd_initialize(&config);
//    pbd_body_desc body = {...};
//    pbd_collider_desc collider = {...};
//    id = pbd_create_body(state, &body, &collider);
//    while (1) {
//        pbd_step(state, deltaTime);
//    }
//    pbd_deinitialize(state);
//
// Contracts:
// - pbd_state_t is opaque, caller owns the returned handle and frees
//   it with pbd_deinitialize().
// - Coordinates use screen axes (positive Y is down) and body
//   positions are body centers.
// - The pbd_callbacks struct is value-copied into the state at init time,
//   the struct itself need not stay alive afterwards, but the user_data
//   pointer inside it is borrowed and must remain valid.
// - Pointers returned from body/query helpers alias internal pools and
//   become invalid after removal or deinitialization.

#ifndef PBD_H
#define PBD_H

// default capacity limits (picked to balance memory vs. usefulness)
#define PBD_DEFAULT_MAX_BODIES         64
#define PBD_DEFAULT_MAX_COLLIDERS      64
#define PBD_DEFAULT_MAX_CONTACTS      128
#define PBD_DEFAULT_SOLVER_ITERATIONS   8
#define PBD_DEFAULT_FIXED_DT            0.016f // ~60 fps

#define PBD_VEC2_DOT(a,b) ((a).x*(b).x + (a).y*(b).y)
#define PBD_VEC2_LEN_SQ(v) ((v).x*(v).x + (v).y*(v).y)
#define PBD_VEC2_SUB(r,a,b) do{(r).x=(a).x-(b).x;(r).y=(a).y-(b).y;}while(0)
#define PBD_VEC2_ADD(r,a,b) do{(r).x=(a).x+(b).x;(r).y=(a).y+(b).y;}while(0)
#define PBD_VEC2_SCALE(r,v,s) do{(r).x=(v).x*(s);(r).y=(v).y*(s);}while(0)

typedef struct {
	float x;
	float y;
} pbd_vec2;

// supported collision shapes
typedef enum {
	PBD_COLLIDER_NONE = 0,
	PBD_COLLIDER_CIRCLE,
	PBD_COLLIDER_RECT
} pbd_collider_type;

// body behavior flags
typedef enum {
	PBD_BODY_DYNAMIC  = 0x0000, // affected by forces and collisions
	PBD_BODY_STATIC   = 0x0001, // infinite mass, doesn't move
	PBD_BODY_KINEMATIC = 0x0002 // follows velocity, ignores forces/impulses
} pbd_body_flags;

// circle defined by radius from collider center
typedef struct {
	float radius;
} pbd_circle_shape;

// axis-aligned rectangle defined by half-widths from center
typedef struct {
	pbd_vec2 scale; // half width/height from center
} pbd_rect_shape;

// collider description attached to a body (one shape per body keeps things fast)
typedef struct {
	pbd_collider_type type;
	pbd_vec2 offset; // offset from body position
	union {
		pbd_circle_shape circle;
		pbd_rect_shape rect;
	} shape;
} pbd_collider_desc;

// initial parameters for creating a rigidbody. Fill the struct, pass to pbd_create_body
typedef struct {
	pbd_vec2 position;       // world position
	pbd_vec2 velocity;       // initial velocity
	pbd_vec2 acceleration;   // constant acceleration (besides gravity)
	float mass;              // 0 or negative = infinite mass (static)
	float restitution;       // bounciness [0,1], 0=no bounce, 1=perfect
	float friction_static;   // static friction coefficient
	float friction_dynamic;  // kinetic friction coefficient
	unsigned short flags;    // pbd_body_flags
	void *user_data;         // arbitrary user pointer
} pbd_body_desc;

// runtime state of a physics body (opaque outside of library except via pbd_get_body)
typedef struct pbd_rigidbody {
	pbd_vec2 position;              // current world position
	pbd_vec2 velocity;              // current velocity
	pbd_vec2 acceleration;          // constant acceleration
	float mass;                     // mass in arbitrary units
	float inverse_mass;             // 1/mass (0 for static bodies)
	float restitution;              // bounce factor
	float friction_static;          // static friction
	float friction_dynamic;         // kinetic friction
	unsigned short flags;           // behavior flags
	unsigned short collider_index;  // associated collider
	void *user_data;                // user pointer
	unsigned char active;           // slot in use
} pbd_rigidbody;

// runtime collider linked to a body
typedef struct pbd_collider {
	unsigned char body_index; // owner body
	pbd_collider_type type;   // shape type
	pbd_vec2 offset;          // offset from body center
	union {
		pbd_circle_shape circle;
		pbd_rect_shape rect;
	} shape;
	unsigned char active;     // slot in use
} pbd_collider;

// collision contact information
typedef struct {
	unsigned char body_a;     // first body index
	unsigned char body_b;     // second body index
	pbd_vec2 normal;          // collision normal (from a to b)
	float penetration;        // overlap depth
	float effective_mass;     // precomputed 1/(inv_mass_a + inv_mass_b) for solver
} pbd_contact_info;

// opaque state handle
typedef struct pbd_state_t pbd_state_t;

// callback signature for collision events
typedef void (*pbd_contact_callback)(pbd_state_t *state,
	const pbd_contact_info *contact, void *user_data);

// collision event callbacks
typedef struct {
	pbd_contact_callback on_contact_begin;   // new collision
	pbd_contact_callback on_contact_end;     // separation
	pbd_contact_callback on_static_overlap;  // dynamic vs static
	void *user_data;                         // passed to callbacks
} pbd_callbacks;

// initialization parameters
typedef struct {
	unsigned char max_bodies;        // max simultaneous bodies
	unsigned char max_colliders;     // max simultaneous colliders
	unsigned char max_contacts;      // max solved contacts; excess is reported
	unsigned char solver_iterations; // impulse/position-correction sweeps per step
	float fixed_time_step;           // default timestep if dt <= 0
	pbd_vec2 gravity;                // global gravity acceleration
	const pbd_callbacks *callbacks;  // optional event handlers
} pbd_config_t;

// fill configuration structure with default values
//
// parameters:
//   config: pointer to configuration structure to initialize
void pbd_get_default_config(pbd_config_t *config);

// initialize physics simulation state and allocate internal pools
//
// parameters:
//   config: pointer to configuration structure with simulation parameters
//
// returns: pointer to opaque state handle, or NULL on failure
pbd_state_t *pbd_initialize(const pbd_config_t *config);

// free all resources associated with state
//
// parameters:
//   state: pointer to state handle returned by pbd_initialize() (safe to pass NULL)
void pbd_deinitialize(pbd_state_t *state);

// update or clear collision callbacks at runtime
//
// parameters:
//   state: pointer to state handle
//   callbacks: pointer to callback table, or NULL to disable event handling
void pbd_set_callbacks(pbd_state_t *state, const pbd_callbacks *callbacks);

// create new body with attached collider
//
// parameters:
//   state: pointer to state handle
//   body: pointer to body initialization parameters
//   collider: pointer to collider initialization parameters
//
// returns: body index on success, -1 on failure
int pbd_create_body(pbd_state_t *state, const pbd_body_desc *body,
	const pbd_collider_desc *collider);

// remove body and its collider from simulation
//
// parameters:
//   state: pointer to state handle
//   body_id: body id returned by pbd_create_body() (safe to pass invalid id)
void pbd_remove_body(pbd_state_t *state, int body_id);

// get mutable access to body for position or velocity updates
//
// parameters:
//   state: pointer to state handle
//   body_id: body id returned by pbd_create_body()
//
// returns: pointer to body data, or NULL if id is invalid or body is inactive
pbd_rigidbody *pbd_get_body(pbd_state_t *state, int body_id);

// get current number of active bodies
//
// parameters:
//   state: pointer to state handle
//
// returns: number of active bodies
unsigned char pbd_get_body_count(const pbd_state_t *state);

// return the number of contacts omitted by the most recent step because
// max_contacts was exhausted; zero means contacts and callbacks were complete
unsigned int pbd_get_dropped_contact_count(const pbd_state_t *state);

// Advance one step: integrate acceleration/velocity, build contacts once,
// sweep velocity impulses and overlap corrections, then dispatch callbacks.
// Dynamic bodies update velocity before position (semi-implicit Euler),
// kinematic bodies move at their assigned velocity. Timesteps are capped at
// 0.1 seconds.
//
// parameters:
//   state: pointer to state handle
//   deltaTime: time step in seconds, or <= 0 to use fixed_time_step from config
void pbd_step(pbd_state_t *state, float deltaTime);

#endif
