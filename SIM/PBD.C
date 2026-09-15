// 2D rigid-body solver for 16-bit DOS with weak FPU coprocessors (8087,
// 80287, 80387, 486DX): semi-implicit Euler integration, pairwise collision
// detection, sequential velocity impulses and direct position correction.
// Contacts are built once per step, solver sweeps update velocities,
// positions and remaining penetration using those contact normals.
// The following optimization strategies are applied:
//
// 1. Branchless absolute value - fabs() uses FPU compare + conditional.
//    - solution: bit manipulation to clear sign bit directly
//                union { float f; long i; } with i &= 0x7FFFFFFF
//                eliminates branch misprediction
//
// 2. Fast inverse square root (Quake-style) - sqrt() is very slow,
//    1 / sqrt() needs division too.
//    - solution: 0x5f3759df magic number approximation
//                bit manipulation + one Newton-Raphson iteration
//                ~1% error, sufficient for physics normalization
//                much faster than sqrt + division
//
// 3. Avoid division via inv_sqrt identity - computing distance from distance_sq
//    via 1.0 / inv_sqrt is slow.
//    - computing distance from distance_sq via 1.0/inv_sqrt is slow
//    - solution: distance = distance_sq * inv_sqrt(distance_sq)
//                one multiply vs one division
//
// 4. Macro inlining for hot paths - function call overhead for collider center
//    calculation.
//    - function call overhead for collider center calculation
//    - solution: _COLLIDER_CENTER_X/Y macros instead of function
//                eliminates stack frame, parameter passing, return
//    - note: _collider_center() function kept for cold paths
//
// 5. Precomputed inverse mass sum - 1 / (mass_a + mass_b) computed per solver
//    iteration.
//    - 1 / (mass_a + mass_b) computed per solver iteration
//    - solution: compute once in _build_contacts(), store in contact struct
//                division done once per contact, not iterations×contacts times
//
// 6. Local variable caching - repeated struct->field dereferences are slow.
//    - repeated struct->field dereferences are slow
//    - solution: cache frequently accessed values in local variables
//                register allocation instead of memory access
//    - applied in: _resolve_contact(), _build_contacts()
//
// 7. Float constant caching - FPU loads 0.5f from memory each time.
//    - solution: store in local variable, reuse
//    - applied in: _resolve_contact() (half = 0.5f)

#include <stdlib.h>
#include <string.h>

#include "pbd.h"

// numerical tolerances for collision detection and resolution
#define PBD_EPSILON 1.0e-5f              // floating point comparison threshold
#define PBD_CORRECTION_PERCENT 0.4f      // fraction of excess overlap removed per sweep
#define PBD_CORRECTION_SLOP 0.001f       // allowed penetration before correction

// branchless absolute value (avoids FPU compare + branch on 386/486)
static float _fabs(float x) {
    union { float f; long i; } u;
    u.f = x;
    u.i &= 0x7FFFFFFF; // clear sign bit
    return u.f;
}

// inline collider center calculation (avoids struct return overhead)
#define _COLLIDER_CENTER_X(body, col) ((body)->position.x + (col)->offset.x)
#define _COLLIDER_CENTER_Y(body, col) ((body)->position.y + (col)->offset.y)

// contact pair for tracking collision state changes
typedef struct {
    unsigned char a; // first body (always < b)
    unsigned char b; // second body
} _pair;

// internal solver state
struct pbd_state_t {
    // configuration
    pbd_config_t config;         // user config copy
    pbd_callbacks callbacks;     // event handlers copy
    int callbacks_enabled;       // callbacks active flag

    // object pools (dense arrays indexed by unsigned char for DOS friendliness)
    pbd_rigidbody *bodies;       // body array [body_capacity]
    pbd_collider  *colliders;    // collider array [collider_capacity]
    pbd_contact_info *contacts; // detected contacts [contact_capacity]
    _pair *pairs_prev;           // last frame's collision pairs
    _pair *pairs_curr;           // this frame's collision pairs

    // capacity limits (mirrors config values for quick access)
    unsigned char body_capacity;      // max bodies
    unsigned char collider_capacity; // max colliders
    unsigned char contact_capacity;   // max contacts
    unsigned char solver_iterations; // solver iteration count

    // active counts (increment/decrement as slots are allocated/freed)
    unsigned char body_count;         // active bodies
    unsigned char collider_count;     // active colliders
    unsigned char contact_count;      // detected contacts this frame
    unsigned char prev_pair_count;    // pairs from last frame
    unsigned char curr_pair_count;    // pairs this frame
    unsigned int dropped_contact_count; // contacts omitted by this frame's capacity
};

// fast approximate inverse square root (Quake-style)
static float _inv_sqrt(float x) {
    float xhalf = 0.5f * x;
    union { float f; long i; } u;
    u.f = x;
    u.i = 0x5f3759df - (u.i >> 1); // magic approximation
    x = u.f;
    x = x * (1.5f - xhalf * x * x); // single Newton-Raphson refinement
    return x;
}

// Populates a user-supplied configuration with safe defaults.
// Callers can zero the struct and only touch the knobs they care about.
static void _apply_defaults(pbd_config_t *config) {
    if (config->max_bodies == 0) config->max_bodies = PBD_DEFAULT_MAX_BODIES;
    if (config->max_colliders == 0) config->max_colliders = PBD_DEFAULT_MAX_COLLIDERS;
    if (config->max_contacts == 0) config->max_contacts = PBD_DEFAULT_MAX_CONTACTS;
    if (config->solver_iterations == 0) config->solver_iterations = PBD_DEFAULT_SOLVER_ITERATIONS;
    if (config->fixed_time_step <= 0.0f) config->fixed_time_step = PBD_DEFAULT_FIXED_DT;
}

// scans across the pools looking for an inactive slot to reuse.
static int _find_free_body(const pbd_state_t *context) {
    unsigned char i;
    if (!context) return -1;
    for (i = 0; i < context->body_capacity; ++i) {
        if (!context->bodies[i].active) return i;
    }
    return -1;
}

static int _find_free_collider(const pbd_state_t *context) {
    unsigned char i;
    if (!context) return -1;
    for (i = 0; i < context->collider_capacity; ++i) {
        if (!context->colliders[i].active) return i;
    }
    return -1;
}

// Linear search used when determining begin/end events.
// Lists are short (<= contact_capacity) so the overhead is negligible.
static int _pair_in_list(const _pair *list, unsigned char count, unsigned char a, unsigned char b) {
    unsigned char i;
    unsigned char la = (a < b) ? a : b; // canonical first
    unsigned char lb = (a < b) ? b : a; // canonical second

    for (i = 0; i < count; ++i) {
        if (list[i].a == la && list[i].b == lb) return 1;
    }
    return 0;
}

// move the "current frame" collision pair array into the "previous frame"
// buffer so that begin/end events can be derived in the next step
static void _copy_pairs(pbd_state_t *context) {
    // clamp to capacity if somehow exceeded
    if (context->curr_pair_count > context->contact_capacity)
        context->curr_pair_count = context->contact_capacity;

    // copy current to previous
    memcpy(context->pairs_prev, context->pairs_curr,
        sizeof(_pair) * context->curr_pair_count);
    context->prev_pair_count = context->curr_pair_count;
    context->curr_pair_count = 0; // reset for next frame
}

// Pushes a body index pair into the "current frame" array. Canonical ordering
// (a < b) makes downstream comparisons trivial.
// Returns -1 if we ran out of space, in that case callbacks skip extra pairs.
static int _store_pair(pbd_state_t *context, unsigned char a, unsigned char b) {
    _pair *entry;

    // canonical ordering: smaller index first
    if (a > b) {
        unsigned char tmp = a;
        a = b;
        b = tmp;
    }

    // add new pair if space available
    if (context->curr_pair_count >= context->contact_capacity) return -1;

    entry = &context->pairs_curr[context->curr_pair_count++];
    entry->a = a;
    entry->b = b;
    return 0;
}

// distance test - compare squared distance between centers with squared
// sum of radii. Handles coincident centers by emitting an arbitrary normal,
// so downstream math never divides by zero.
static int _circle_vs_circle(const pbd_vec2 *a_center, const pbd_circle_shape *a,
    const pbd_vec2 *b_center, const pbd_circle_shape *b, pbd_contact_info *contact) {
    pbd_vec2 delta;
    float radius_sum = a->radius + b->radius;
    float distance_sq;
    float inv_distance;
    float distance;
    
    PBD_VEC2_SUB(delta, *b_center, *a_center);
    distance_sq = PBD_VEC2_LEN_SQ(delta);

    // no collision if distance exceeds combined radii
    if (distance_sq > radius_sum * radius_sum) return 0;

    // handle coincident centers
    if (distance_sq < PBD_EPSILON) {
        // arbitrary separation direction
        contact->normal.x = 0.0f;
        contact->normal.y = 1.0f;
        contact->penetration = radius_sum;
    } else {
        // normal points from a to b, approximate normalization
        // use distance_sq * inv_distance instead of 1/inv_distance (avoids FPU div)
        inv_distance = _inv_sqrt(distance_sq);
        distance = distance_sq * inv_distance;  // ≈ sqrt(distance_sq)
        contact->normal.x = delta.x * inv_distance;
        contact->normal.y = delta.y * inv_distance;
        contact->penetration = radius_sum - distance;
    }
    return 1;
}

// axis-aligned rectangle overlap test
static int _rect_vs_rect(const pbd_vec2 *a_center, const pbd_rect_shape *a,
    const pbd_vec2 *b_center, const pbd_rect_shape *b, pbd_contact_info *contact) {
    float overlap_x, overlap_y;
    pbd_vec2 delta;
    PBD_VEC2_SUB(delta, *b_center, *a_center);
    
    // branchless absolute value for overlap calculation
    overlap_x = (a->scale.x + b->scale.x) - _fabs(delta.x);
    overlap_y = (a->scale.y + b->scale.y) - _fabs(delta.y);

    // no collision if separated on either axis
    if (overlap_x <= 0.0f || overlap_y <= 0.0f) return 0;

    // push along axis of minimum penetration
    if (overlap_x < overlap_y) {
        contact->penetration = overlap_x;
        contact->normal.x = (delta.x < 0.0f) ? -1.0f : 1.0f;
        contact->normal.y = 0.0f;
    } else {
        contact->penetration = overlap_y;
        contact->normal.x = 0.0f;
        contact->normal.y = (delta.y < 0.0f) ? -1.0f : 1.0f;
    }

    return 1;
}

// Circle-rect intersection test - finds the closest point on the rectangle,
// then compares it to the circle radius. Handles the special case where the
// circle center is inside the rect by pushing along the dominant axis.
static int _circle_vs_rect(const pbd_vec2 *circle_center, const pbd_circle_shape *circle,
    const pbd_vec2 *rect_center, const pbd_rect_shape *rect, int flip_normal,
    pbd_contact_info *contact) {
    pbd_vec2 diff;
    pbd_vec2 clamped;
    float distance_sq;
    pbd_vec2 closest;
    pbd_vec2 normal;
    float distance;
    float inv_distance;
    float radius_sq = circle->radius * circle->radius;
    
    // vector from rect center to circle center
    PBD_VEC2_SUB(diff, *circle_center, *rect_center);

    // clamp to rectangle bounds to find closest point
    clamped.x = (diff.x < -rect->scale.x) ? -rect->scale.x :
        (diff.x > rect->scale.x ? rect->scale.x : diff.x);
    clamped.y = (diff.y < -rect->scale.y) ? -rect->scale.y :
        (diff.y > rect->scale.y ? rect->scale.y : diff.y);

    closest.x = rect_center->x + clamped.x;
    closest.y = rect_center->y + clamped.y;

    // check if closest point is within circle radius
    PBD_VEC2_SUB(normal, *circle_center, closest);
    distance_sq = PBD_VEC2_LEN_SQ(normal);

    // no collision if distance exceeds radius
    if (distance_sq > radius_sq) return 0;

    // handle circle center inside rectangle
    if (distance_sq < PBD_EPSILON) {
        // push out along nearest edge; penetration = radius + distance to that edge
        float dx_edge = rect->scale.x - _fabs(diff.x);
        float dy_edge = rect->scale.y - _fabs(diff.y);
        if (dx_edge < dy_edge) {
            normal.x = (diff.x > 0.0f) ? 1.0f : -1.0f;
            normal.y = 0.0f;
            distance = -dx_edge;
        } else {
            normal.x = 0.0f;
            normal.y = (diff.y > 0.0f) ? 1.0f : -1.0f;
            distance = -dy_edge;
        }
    } else {
        // normal from rect to circle
        
        // fast inverse sqrt for normalization
        inv_distance = _inv_sqrt(distance_sq);
        normal.x *= inv_distance;
        normal.y *= inv_distance;
        
        // multiply instead of divide for distance (faster on x87 FPUs)
        distance = distance_sq * inv_distance;
    }

    // ensure normal points from first body to second body
    if (!flip_normal) {
        normal.x = -normal.x;
        normal.y = -normal.y;
    }

    contact->normal = normal;
    contact->penetration = circle->radius - distance;
    return 1;
}

// Generates up to two manifold points for rect-rect (one per axis on corner hits)
static int _rect_rect_contacts(const pbd_rigidbody *body_a, const pbd_collider *col_a,
    const pbd_rigidbody *body_b, const pbd_collider *col_b, pbd_contact_info out_contacts[2]) {
    pbd_vec2 center_a, center_b, delta;
    const pbd_rect_shape *a = &col_a->shape.rect;
    const pbd_rect_shape *b = &col_b->shape.rect;
    float overlap_x, overlap_y, min_overlap, max_overlap, corner_ratio;
    int count = 0;

    center_a.x = _COLLIDER_CENTER_X(body_a, col_a);
    center_a.y = _COLLIDER_CENTER_Y(body_a, col_a);
    center_b.x = _COLLIDER_CENTER_X(body_b, col_b);
    center_b.y = _COLLIDER_CENTER_Y(body_b, col_b);

    PBD_VEC2_SUB(delta, center_b, center_a);
    overlap_x = (a->scale.x + b->scale.x) - _fabs(delta.x);
    overlap_y = (a->scale.y + b->scale.y) - _fabs(delta.y);

    if (overlap_x <= 0.0f || overlap_y <= 0.0f) return 0;

    min_overlap = (overlap_x < overlap_y) ? overlap_x : overlap_y;
    max_overlap = (overlap_x > overlap_y) ? overlap_x : overlap_y;
    corner_ratio = min_overlap / (max_overlap + PBD_EPSILON);

    if (corner_ratio > 0.5f) {
        // corner: emit two contacts (one per axis) so solver has both constraints
        out_contacts[count].normal.x = (delta.x < 0.0f) ? -1.0f : 1.0f;
        out_contacts[count].normal.y = 0.0f;
        out_contacts[count].penetration = overlap_x;
        count++;

        out_contacts[count].normal.x = 0.0f;
        out_contacts[count].normal.y = (delta.y < 0.0f) ? -1.0f : 1.0f;
        out_contacts[count].penetration = overlap_y;
        count++;
    } else if (overlap_x < overlap_y) {
        out_contacts[count].normal.x = (delta.x < 0.0f) ? -1.0f : 1.0f;
        out_contacts[count].normal.y = 0.0f;
        out_contacts[count].penetration = overlap_x;
        count = 1;
    } else {
        out_contacts[count].normal.x = 0.0f;
        out_contacts[count].normal.y = (delta.y < 0.0f) ? -1.0f : 1.0f;
        out_contacts[count].penetration = overlap_y;
        count = 1;
    }

    return count;
}

// Dispatches to the correct narrow-phase helper depending on the collider
// combination.
// Returns 1 if a valid contact (normal + penetration filled).
static int _intersect(const pbd_rigidbody *body_a, const pbd_collider *collider_a,
    const pbd_rigidbody *body_b, const pbd_collider *collider_b,
    pbd_contact_info *contact) {
    pbd_vec2 center_a, center_b;
    center_a.x = _COLLIDER_CENTER_X(body_a, collider_a);
    center_a.y = _COLLIDER_CENTER_Y(body_a, collider_a);
    center_b.x = _COLLIDER_CENTER_X(body_b, collider_b);
    center_b.y = _COLLIDER_CENTER_Y(body_b, collider_b);

    // circle vs circle
    if (collider_a->type == PBD_COLLIDER_CIRCLE &&
        collider_b->type == PBD_COLLIDER_CIRCLE) {
        return _circle_vs_circle(&center_a, &collider_a->shape.circle,
            &center_b, &collider_b->shape.circle, contact);
    }

    // rect vs rect
    if (collider_a->type == PBD_COLLIDER_RECT &&
        collider_b->type == PBD_COLLIDER_RECT) {
        return _rect_vs_rect(&center_a, &collider_a->shape.rect,
            &center_b, &collider_b->shape.rect, contact);
    }

    // circle vs rect
    if (collider_a->type == PBD_COLLIDER_CIRCLE &&
        collider_b->type == PBD_COLLIDER_RECT) {
        return _circle_vs_rect(&center_a, &collider_a->shape.circle,
            &center_b, &collider_b->shape.rect, 0, contact);
    }

    // rect vs circle (flip normal)
    if (collider_a->type == PBD_COLLIDER_RECT &&
        collider_b->type == PBD_COLLIDER_CIRCLE) {
        int hit = _circle_vs_rect(&center_b, &collider_b->shape.circle,
            &center_a, &collider_a->shape.rect, 1, contact);
        return hit;
    }
    return 0; // unsupported combination
}

// convert arbitrary body ordering into canonical ordering (small index first)
// and searches the current contact list
static pbd_contact_info *_find_contact(pbd_state_t *context, unsigned char a, unsigned char b) {
    unsigned char i;
    unsigned char ra = (a < b) ? a : b; // canonical first
    unsigned char rb = (a < b) ? b : a; // canonical second

    for (i = 0; i < context->contact_count; ++i) {
        pbd_contact_info *info = &context->contacts[i];
        // normalize contact pair for comparison
        unsigned char ia = (info->body_a < info->body_b) ? info->body_a : info->body_b;
        unsigned char ib = (info->body_a < info->body_b) ? info->body_b : info->body_a;
        if (ia == ra && ib == rb) return info;
    }
    return NULL;
}

// Contact resolution (impulse + position correction).
// Single contact resolved through:
// - normal impulse (bounce)
// - friction impulse (Coulomb model)
// - inverse-mass-weighted position correction
static void _resolve_contact(pbd_state_t *context, pbd_contact_info *contact) {
    pbd_rigidbody *body_a = &context->bodies[contact->body_a];
    pbd_rigidbody *body_b = &context->bodies[contact->body_b];
    
    // cache inverse masses to avoid repeated pointer dereferences
    float inv_mass_a = body_a->inverse_mass;
    float inv_mass_b = body_b->inverse_mass;
    float effective_mass = contact->effective_mass;

    float half = 0.5f;
    
    pbd_vec2 normal = contact->normal;
    pbd_vec2 rv;
    float vel_along_normal;
    float restitution;
    float j;

    // both bodies are immovable (static and/or kinematic), nothing to resolve
    if (effective_mass == 0.0f) return;

    // calculate relative velocity at contact point
    rv.x = body_b->velocity.x - body_a->velocity.x;
    rv.y = body_b->velocity.y - body_a->velocity.y;
    vel_along_normal = PBD_VEC2_DOT(rv, normal);

    // Impulse and friction only apply while the bodies are approaching. When
    // they are separating (vel_along_normal > 0) there is no collision response
    // to compute, but the bodies may still be overlapping, so the positional
    // correction below must run regardless. Returning here on separation was
    // what let objects sink into platforms after a bounce.
    if (vel_along_normal <= 0.0f) {
        // average restitution for bounce (use cached half)
        restitution = (body_a->restitution + body_b->restitution) * half;

        // impulse magnitude from momentum conservation
        j = -(1.0f + restitution) * vel_along_normal * effective_mass;

        // apply normal impulse to both bodies (use cached inv_mass)
        if (inv_mass_a > 0.0f) {
            float impulse_a = j * inv_mass_a;
            body_a->velocity.x -= normal.x * impulse_a;
            body_a->velocity.y -= normal.y * impulse_a;
        }
        if (inv_mass_b > 0.0f) {
            float impulse_b = j * inv_mass_b;
            body_b->velocity.x += normal.x * impulse_b;
            body_b->velocity.y += normal.y * impulse_b;
        }

        // friction computation using coulomb model
        rv.x = body_b->velocity.x - body_a->velocity.x;
        rv.y = body_b->velocity.y - body_a->velocity.y;
        {
            pbd_vec2 tangent;
            float tangent_len_sq;
            float inv_tangent_len;
            float jt;
            float mu_static;
            float mu_dynamic;
            pbd_vec2 friction_impulse;
            float rv_dot_n;

            // project relative velocity onto tangent plane
            rv_dot_n = PBD_VEC2_DOT(rv, normal);
            tangent.x = rv.x - normal.x * rv_dot_n;
            tangent.y = rv.y - normal.y * rv_dot_n;
            tangent_len_sq = PBD_VEC2_LEN_SQ(tangent);

            // normalize tangent using fast inverse sqrt
            if (tangent_len_sq > PBD_EPSILON) {
                inv_tangent_len = _inv_sqrt(tangent_len_sq);
                tangent.x *= inv_tangent_len;
                tangent.y *= inv_tangent_len;
            } else {
                tangent.x = 0.0f;
                tangent.y = 0.0f;
            }

            // tangential impulse for friction
            jt = -PBD_VEC2_DOT(rv, tangent) * effective_mass;

            // average friction coefficients (use cached half)
            mu_static = half * (body_a->friction_static + body_b->friction_static);
            mu_dynamic = half * (body_a->friction_dynamic + body_b->friction_dynamic);

            // coulomb friction: static vs dynamic
            if (_fabs(jt) < j * mu_static) {
                friction_impulse.x = tangent.x * jt;
                friction_impulse.y = tangent.y * jt;
            } else {
                float dynamic_impulse = -j * mu_dynamic;
                friction_impulse.x = tangent.x * dynamic_impulse;
                friction_impulse.y = tangent.y * dynamic_impulse;
            }

            // apply friction impulse (use cached inv_mass)
            if (inv_mass_a > 0.0f) {
                body_a->velocity.x -= friction_impulse.x * inv_mass_a;
                body_a->velocity.y -= friction_impulse.y * inv_mass_a;
            }
            if (inv_mass_b > 0.0f) {
                body_b->velocity.x += friction_impulse.x * inv_mass_b;
                body_b->velocity.y += friction_impulse.y * inv_mass_b;
            }
        }
    }

    // Correct excess overlap even when the bodies are separating. This moves
    // positions directly, does not add a penetration-bias velocity impulse.
    {
        float penetration = (contact->penetration > 0.0f) ? contact->penetration : 0.0f;
        float correction_mag = (penetration - PBD_CORRECTION_SLOP);
        pbd_vec2 correction;

        if (correction_mag <= 0.0f) return;

        correction_mag = correction_mag * effective_mass * PBD_CORRECTION_PERCENT;
        correction.x = normal.x * correction_mag;
        correction.y = normal.y * correction_mag;

        // push bodies apart (use cached inv_mass)
        if (inv_mass_a > 0.0f) {
            body_a->position.x -= correction.x * inv_mass_a;
            body_a->position.y -= correction.y * inv_mass_a;
        }
        if (inv_mass_b > 0.0f) {
            body_b->position.x += correction.x * inv_mass_b;
            body_b->position.y += correction.y * inv_mass_b;
        }

        // consume the separation just applied so the next solver sweep
        // corrects the remaining penetration instead of re-applying the
        // full correction from the stale pre-solve value
        contact->penetration = penetration - correction_mag * (inv_mass_a + inv_mass_b);
    }
}

// Runs a brute-force broad phase (O(n^2) pair checks) followed by narrow phase
// intersection tests. For the intended body counts (<64) this is faster and
// simpler than maintaining a spatial index. Populates the contact array and
// records which body pairs were touching in the current frame.
// Optimized: caches loop invariants, precomputes effective_mass per contact
static void _build_contacts(pbd_state_t *context) {
    unsigned char i, j;
    unsigned char active_checked = 0;
    
    // cache frequently accessed context fields to avoid pointer dereferences
    unsigned char col_cap = context->collider_capacity;
    unsigned char col_count = context->collider_count;
    unsigned char contact_cap = context->contact_capacity;
    pbd_collider *colliders = context->colliders;
    pbd_rigidbody *bodies = context->bodies;
    pbd_contact_info *contacts = context->contacts;

    context->contact_count = 0;
    context->curr_pair_count = 0;
    context->dropped_contact_count = 0;

    // early exit if no active colliders
    if (col_count == 0) return;

    // brute force O(n²) collision detection
    for (i = 0; i < col_cap && active_checked < col_count; ++i) {
        pbd_collider *col_a = &colliders[i];
        pbd_rigidbody *body_a;
        unsigned char active_inner = active_checked + 1;

        if (!col_a->active) continue;
        active_checked++;
        
        body_a = &bodies[col_a->body_index];
        if (!body_a->active) continue;

        // check all colliders with higher index
        for (j = i + 1; j < col_cap && active_inner < col_count; ++j) {
            pbd_collider *col_b = &colliders[j];
            pbd_rigidbody *body_b;
            pbd_contact_info contact;
            float effective_mass;

            if (!col_b->active) continue;
            active_inner++;
            
            body_b = &bodies[col_b->body_index];
            if (!body_b->active) continue;
            
            // skip static-static pairs as they never move
            if ((body_a->flags & PBD_BODY_STATIC) && (body_b->flags & PBD_BODY_STATIC))
                continue;

            // precompute effective mass for solver (avoids division per iteration)
            effective_mass = body_a->inverse_mass + body_b->inverse_mass;
            if (effective_mass > 0.0f) {
                effective_mass = 1.0f / effective_mass;
            }

            // rect-rect corner manifold: emit up to 2 contacts (one per axis)
            if (col_a->type == PBD_COLLIDER_RECT && col_b->type == PBD_COLLIDER_RECT) {
                pbd_contact_info contacts_local[2];
                int k, contact_count = _rect_rect_contacts(body_a, col_a, body_b, col_b, contacts_local);
                int pair_added = 0;
                if ((unsigned int)context->contact_count +
                    (unsigned int)contact_count > (unsigned int)contact_cap) {
                    context->dropped_contact_count += (unsigned int)contact_count;
                    continue;
                }
                for (k = 0; k < contact_count; ++k) {
                    contact = contacts_local[k];
                    contact.body_a = col_a->body_index;
                    contact.body_b = col_b->body_index;
                    contact.effective_mass = effective_mass;
                    contacts[context->contact_count++] = contact;
                    if (!pair_added) {
                        _store_pair(context, contact.body_a, contact.body_b);
                        pair_added = 1;
                    }
                }
                continue;
            }

            // narrow phase: exact intersection test
            if (!_intersect(body_a, col_a, body_b, col_b, &contact))
                continue;

            contact.body_a = col_a->body_index;
            contact.body_b = col_b->body_index;
            contact.effective_mass = effective_mass;

            // store contact and track pair for callbacks
            if (context->contact_count < contact_cap) {
                contacts[context->contact_count++] = contact;
                _store_pair(context, contact.body_a, contact.body_b);
            } else {
                context->dropped_contact_count++;
            }
        }
    }
}

// Gauss-Seidel style iterative solver - sweeps across all contacts several
// times so impulses can propagate (body A pushes B, B pushes C, etc.)
static void _solve_contacts(pbd_state_t *context) {
    unsigned char iteration, i;

    if (context->contact_count == 0) return;

    // multiple iterations improve convergence (each iteration refines the solution)
    for (iteration = 0; iteration < context->solver_iterations; ++iteration) {
        for (i = 0; i < context->contact_count; ++i) {
            _resolve_contact(context, &context->contacts[i]);
        }
    }
}

// Collision event bookkeeping:
// - static overlaps (dynamic vs. static) each frame they persist
// - begin events when a pair first appears
// - end events when a pair disappears
static void _dispatch_events(pbd_state_t *context) {
    unsigned char i;

    // An incomplete pair set cannot produce truthful begin/end transitions, so
    // the events are skipped. The history must still advance, otherwise the next
    // clean frame would diff against the stale pre-overflow set and fire false
    // begins and ends for pairs that never actually changed.
    if (context->dropped_contact_count != 0) {
        _copy_pairs(context);
        return;
    }

    // just update pair tracking if callbacks disabled
    if (!context->callbacks_enabled) {
        _copy_pairs(context);
        return;
    }

    // process current frame pairs
    for (i = 0; i < context->curr_pair_count; ++i) {
        _pair *pair = &context->pairs_curr[i];
        pbd_contact_info *info = _find_contact(context, pair->a, pair->b);
        
        // fire static overlap for dynamic-static pairs
        if (info && context->callbacks.on_static_overlap) {
            const pbd_rigidbody *a = &context->bodies[pair->a];
            const pbd_rigidbody *b = &context->bodies[pair->b];
            if (((a->flags & PBD_BODY_STATIC) && b->inverse_mass > 0.0f) ||
                ((b->flags & PBD_BODY_STATIC) && a->inverse_mass > 0.0f)) {
                context->callbacks.on_static_overlap(context, info, context->callbacks.user_data);
            }
        }

        // fire begin event for new pairs
        if (!_pair_in_list(context->pairs_prev, context->prev_pair_count, pair->a, pair->b)) {
            if (context->callbacks.on_contact_begin && info) {
                context->callbacks.on_contact_begin(context, info, context->callbacks.user_data);
            }
        }
    }

    // fire end event for separated pairs
    for (i = 0; i < context->prev_pair_count; ++i) {
        _pair *pair = &context->pairs_prev[i];
        if (!_pair_in_list(context->pairs_curr, context->curr_pair_count, pair->a, pair->b)) {
            if (context->callbacks.on_contact_end) {
                // create minimal info for separation event
                pbd_contact_info info;
                memset(&info, 0, sizeof(info));
                info.body_a = pair->a;
                info.body_b = pair->b;
                context->callbacks.on_contact_end(context, &info, context->callbacks.user_data);
            }
        }
    }

    // save current pairs for next frame comparison
    _copy_pairs(context);
}

// Dynamic bodies derive velocity from acceleration and then position from the
// velocity (semi-implicit Euler). Kinematic bodies advance at their assigned
// velocity. Static bodies and other zero-inverse-mass bodies are skipped.
static void _integrate(pbd_state_t *context, float dt) {
    unsigned char i;
    pbd_vec2 gravity = context->config.gravity;

    // only iterate over active bodies for performance
    for (i = 0; i < context->body_capacity; ++i) {
        pbd_rigidbody *body = &context->bodies[i];
        pbd_vec2 accel;

        if (!body->active) continue; // free slot
        if (body->flags & PBD_BODY_STATIC) continue;
        if (body->flags & PBD_BODY_KINEMATIC) {
            body->position.x += body->velocity.x * dt;
            body->position.y += body->velocity.y * dt;
            continue;
        }
        if (body->inverse_mass == 0.0f) continue;

        // combine user acceleration with gravity for dynamic bodies
        accel = body->acceleration;
        accel.x += gravity.x;
        accel.y += gravity.y;

        // semi-implicit Euler: update velocity first, then position
        body->velocity.x += accel.x * dt;
        body->velocity.y += accel.y * dt;
        body->position.x += body->velocity.x * dt;
        body->position.y += body->velocity.y * dt;
    }
}


pbd_state_t *pbd_initialize(const pbd_config_t *config) {
    pbd_state_t *state;
    pbd_config_t local;

    if (!config) return NULL;
    memset(&local, 0, sizeof(local));
    local = *config; // copy user config
    _apply_defaults(&local);

    state = (pbd_state_t*)malloc(sizeof(pbd_state_t));
    if (!state) return NULL;
    memset(state, 0, sizeof(pbd_state_t));

    state->config = local;
    state->body_capacity = local.max_bodies;
    state->collider_capacity = local.max_colliders;
    state->contact_capacity = local.max_contacts;
    state->solver_iterations = local.solver_iterations;

    // allocate dense pools up front to avoid fragmentation mid-gameplay
    state->bodies = (pbd_rigidbody*)calloc(state->body_capacity, sizeof(pbd_rigidbody));
    state->colliders = (pbd_collider*)calloc(state->collider_capacity, sizeof(pbd_collider));
    state->contacts = (pbd_contact_info*)calloc(state->contact_capacity, sizeof(pbd_contact_info));
    state->pairs_prev = (_pair*)calloc(state->contact_capacity, sizeof(_pair));
    state->pairs_curr = (_pair*)calloc(state->contact_capacity, sizeof(_pair));

    if (!state->bodies || !state->colliders || !state->contacts ||
        !state->pairs_prev || !state->pairs_curr) {
        pbd_deinitialize(state);
        return NULL;
    }

    if (local.callbacks) {
        state->callbacks = *local.callbacks;
        state->callbacks_enabled = (state->callbacks.on_contact_begin ||
            state->callbacks.on_contact_end ||
            state->callbacks.on_static_overlap) ? 1 : 0;
        state->callbacks.user_data = local.callbacks->user_data;
    } else {
        memset(&state->callbacks, 0, sizeof(state->callbacks));
        state->callbacks_enabled = 0;
    }

    return state;
}

void pbd_deinitialize(pbd_state_t *state) {
    if (!state) return;
    free(state->bodies);
    free(state->colliders);
    free(state->contacts);
    free(state->pairs_prev);
    free(state->pairs_curr);
    free(state);
}

void pbd_set_callbacks(pbd_state_t *state, const pbd_callbacks *callbacks) {
    if (!state) return;
    if (callbacks) {
        state->callbacks = *callbacks;
        state->callbacks_enabled = (callbacks->on_contact_begin ||
            callbacks->on_contact_end ||
            callbacks->on_static_overlap) ? 1 : 0;
    } else {
        memset(&state->callbacks, 0, sizeof(state->callbacks));
        state->callbacks_enabled = 0;
    }
}

int pbd_create_body(pbd_state_t *state, const pbd_body_desc *body_desc,
    const pbd_collider_desc *collider_desc) {
    int body_index, collider_index;
    pbd_rigidbody *body;
    pbd_collider *col;

    if (!state || !body_desc || !collider_desc) return -1;

    // check capacity before searching for free slots
    if (state->body_count >= state->body_capacity ||
        state->collider_count >= state->collider_capacity) {
        return -1;
    }

    body_index = _find_free_body(state);
    collider_index = _find_free_collider(state);
    if (body_index < 0 || collider_index < 0) return -1;

    body = &state->bodies[body_index];
    memset(body, 0, sizeof(*body));
    body->position = body_desc->position;
    body->velocity = body_desc->velocity;
    body->acceleration = body_desc->acceleration;
    body->mass = (body_desc->mass <= 0.0f) ? 0.0f : body_desc->mass;
    body->inverse_mass = (body->mass <= 0.0f ||
        (body_desc->flags & (PBD_BODY_STATIC | PBD_BODY_KINEMATIC))) ?
        0.0f : (1.0f / body->mass); // static/kinematic bodies reject impulses
    body->restitution = (body_desc->restitution < 0.0f) ? 0.0f : body_desc->restitution;
    body->friction_static = (body_desc->friction_static < 0.0f) ?
        0.0f : body_desc->friction_static;
    body->friction_dynamic = (body_desc->friction_dynamic < 0.0f) ?
        0.0f : body_desc->friction_dynamic;
    body->flags = body_desc->flags;
    body->user_data = body_desc->user_data;
    body->collider_index = (unsigned char)collider_index;
    body->active = 1;

    col = &state->colliders[collider_index];
    memset(col, 0, sizeof(*col));
    col->body_index = (unsigned char)body_index;
    col->type = collider_desc->type;
    col->offset = collider_desc->offset;
    col->active = 1;
    if (collider_desc->type == PBD_COLLIDER_CIRCLE) {
        col->shape.circle = collider_desc->shape.circle;
    } else if (collider_desc->type == PBD_COLLIDER_RECT) {
        col->shape.rect = collider_desc->shape.rect;
    }

    state->body_count++;
    state->collider_count++;

    return body_index;
}

void pbd_remove_body(pbd_state_t *state, int body_id) {
    pbd_rigidbody *body;
    pbd_collider *col;
    unsigned char i;

    if (!state || body_id < 0 || body_id >= state->body_capacity) return;
    body = &state->bodies[body_id];
    if (!body->active) return;

    if (body->collider_index < state->collider_capacity) {
        col = &state->colliders[body->collider_index];
        col->active = 0;
        if (state->collider_count > 0) state->collider_count--;
    }

    body->active = 0;
    if (state->body_count > 0) state->body_count--;

    // Drop the removed body from collision history so a recycled slot cannot
    // fire a stale end event or suppress a real begin event. Both buffers are
    // purged with swap-with-last to keep them dense.
    for (i = 0; i < state->prev_pair_count; ++i) {
        if (state->pairs_prev[i].a == (unsigned char)body_id ||
            state->pairs_prev[i].b == (unsigned char)body_id) {
            state->prev_pair_count--;
            state->pairs_prev[i] = state->pairs_prev[state->prev_pair_count];
            --i;
        }
    }
    for (i = 0; i < state->curr_pair_count; ++i) {
        if (state->pairs_curr[i].a == (unsigned char)body_id ||
            state->pairs_curr[i].b == (unsigned char)body_id) {
            state->curr_pair_count--;
            state->pairs_curr[i] = state->pairs_curr[state->curr_pair_count];
            --i;
        }
    }
}

pbd_rigidbody *pbd_get_body(pbd_state_t *state, int body_id) {
    if (!state || body_id < 0 || body_id >= state->body_capacity) return NULL;
    if (!state->bodies[body_id].active) return NULL;
    return &state->bodies[body_id];
}

unsigned char pbd_get_body_count(const pbd_state_t *state) {
    return state ? state->body_count : 0;
}

unsigned int pbd_get_dropped_contact_count(const pbd_state_t *state) {
    return state ? state->dropped_contact_count : 0;
}

void pbd_step(pbd_state_t *state, float deltaTime) {
    if (!state) return;
    
    // use default timestep if not provided
    if (deltaTime <= 0.0f) deltaTime = state->config.fixed_time_step;
    if (deltaTime <= 0.0f) deltaTime = PBD_DEFAULT_FIXED_DT;
    // clamp excessively large timesteps to preserve stability
    if (deltaTime > 0.1f) deltaTime = 0.1f;

    // physics pipeline
    _integrate(state, deltaTime);    // integrate acceleration, velocity, position
    _build_contacts(state);          // detect collisions
    _solve_contacts(state);          // resolve overlaps and apply impulses
    _dispatch_events(state);         // notify user of collision events
}

void pbd_get_default_config(pbd_config_t *config) {
    if (!config) return;

    memset(config, 0, sizeof(*config));
    config->max_bodies = PBD_DEFAULT_MAX_BODIES;
    config->max_colliders = PBD_DEFAULT_MAX_COLLIDERS;
    config->max_contacts = PBD_DEFAULT_MAX_CONTACTS;
    config->solver_iterations = PBD_DEFAULT_SOLVER_ITERATIONS;
    config->fixed_time_step = PBD_DEFAULT_FIXED_DT;
}
